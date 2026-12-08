#include "android_cpu.h"
#include "dispatch.h"
#include "memop.h"
#include "mem_profile.h"
#include "mmu.h"
#include "platform.h"
#include "translate.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CODE_PA = 0x10000, DATA_PA = 0x20000, DEVICE_PA = 0x40000, PT_PA = 0x60000, DATA_BYTES = 8192 };
typedef struct { uint64_t offset, value; unsigned bytes, write; } Access;
static Access accesses[128];
static unsigned access_count;
static _Alignas(16384) uint8_t code_page[4096], data[DATA_BYTES];
static _Alignas(16384) uint64_t tables[2048];
static HvMachine machine;
static HvCpu cpu;
static int mapping;
static int reuse_blocks;

static uint64_t read_device(void *opaque, uint64_t offset, unsigned bytes) {
    (void)opaque;
    uint64_t value = offset * 0x01010101ull + bytes;
    assert(access_count < 128);
    accesses[access_count++] = (Access){offset, value, bytes, 0};
    return value;
}

static void write_device(void *opaque, uint64_t offset, uint64_t value, unsigned bytes) {
    (void)opaque;
    assert(access_count < 128);
    accesses[access_count++] = (Access){offset, value, bytes, 1};
}

typedef struct {
    uint64_t x[31], sp, pc, nzcv, elr, esr, far, spsr, sp_el0, sp_el1, daif, extra, fpcr, fpsr;
    __uint128_t v[32];
    uint8_t bytes[DATA_BYTES];
    Access accesses[128];
    unsigned count, level;
    int reason;
} Result;

static void run(const uint32_t *program, unsigned count, uint64_t base, int mode,
    int level, int warm, int readonly, int code_data, Result *result) {
    if (!reuse_blocks) hv_flush_blocks(&machine);
    hv_knob[HV_K_GROUPS] = mode;
    memcpy(code_page, program, count * 4);
    for (unsigned i = 0; i < DATA_BYTES; i++) data[i] = (i * 73 + i / 7) & 255;
    machine.ram[1].readonly = readonly;
    machine.ram[1].code_pages[0] = code_data;
    hv_cpu_reset(&cpu, &machine);
    cpu.pc_state->last_refill_key = 0; /* fixture starts a fresh execution, not a refill retry */
    cpu.pc = CODE_PA;
    cpu.sp = cpu.sp_el1 = base;
    cpu.el = cpu.spsel = (uint32_t)level;
    cpu.vbar_el1 = 0x11000;
    cpu.cpacr_el1 = 3u << 20;
    cpu.nzcv = 0xa0000000;
    cpu.fpcr = (1u << 26) | (1u << 24);
    cpu.fpsr = 0x0800009f;
    for (unsigned reg = 0; reg < 31; reg++) cpu.x[reg] = 0x567800 + reg;
    cpu.x[0] = base;
    for (unsigned reg = 0; reg < 32; reg++) cpu.v[reg] = ((__uint128_t)(0xaabbcc00 + reg) << 64) | (0x99887700 + reg);
    if (mapping) {
        memset(tables, 0, sizeof tables);
        tables[0] = (PT_PA + 4096) | 3;
        tables[512] = (PT_PA + 8192) | 3;
        tables[1024] = (PT_PA + 12288) | 3;
        uint64_t attributes = 3u | 1u << 6 | 3u << 8 | 1u << 10;
        tables[1536 + CODE_PA / 4096] = CODE_PA | attributes | 1u << 7;
        tables[1536 + DATA_PA / 4096] = DATA_PA | attributes;
        tables[1536 + DATA_PA / 4096 + 1] = (DATA_PA + 4096) | attributes;
        if (mapping == 2) tables[1536 + DATA_PA / 4096 + 1] |= 1u << 7; /* second page read-only */
        if (mapping == 3) tables[1536 + DATA_PA / 4096 + 1] = 0; /* second page absent */
        if (mapping == 4) tables[1536 + DATA_PA / 4096] |= 1u << 7;
        if (mapping == 5) {
            tables[1536 + DATA_PA / 4096] = (DATA_PA + 4096) | attributes;
            tables[1536 + DATA_PA / 4096 + 1] = DATA_PA | attributes;
        }
        if (mapping == 6) tables[1536 + DATA_PA / 4096] = 0;
        cpu.mair_el1 = 0xff;
        cpu.tcr_el1 = 16 | 1u << 23 | 5ull << 32;
        cpu.ttbr0_el1 = PT_PA;
        cpu.sctlr_el1 |= 1;
        hv_tlb_flush(&cpu);
    }
    if (warm == 3) {
        uint64_t pa;
        (void)hv_mmu_access(&cpu, DATA_PA, HV_ACC_READ, level, &pa);
        (void)hv_mmu_access(&cpu, DATA_PA + 4096, HV_ACC_READ, level, &pa);
    } else if (warm && (mapping != 6 || base >= DATA_PA + 4096) && base >= DATA_PA && base < DATA_PA + DATA_BYTES) {
        uint64_t pa;
        assert(!hv_mmu_access(&cpu, base, HV_ACC_READ, level, &pa));
        if (warm == 2) (void)hv_mmu_access(&cpu, base + 31, HV_ACC_READ, level, &pa);
    }
    access_count = 0;
    memset(accesses, 0, sizeof accesses);
    machine.stop_pc = CODE_PA + count * 4;
    machine.stop_pc2 = level ? 0x11200 : 0x11400;
    memset(result, 0, sizeof *result);
    result->reason = hv_run(&cpu);
    memcpy(result->x, cpu.x, sizeof cpu.x);
    memcpy(result->v, cpu.v, sizeof cpu.v);
    result->sp = cpu.sp; result->pc = cpu.pc; result->nzcv = cpu.nzcv;
    result->elr = cpu.elr_el1; result->esr = cpu.esr_el1; result->level = cpu.el;
    result->far = cpu.far_el1; result->spsr = cpu.spsr_el1;
    result->sp_el0 = cpu.sp_el0; result->sp_el1 = cpu.sp_el1;
    result->daif = cpu.daif; result->extra = cpu.pstate_extra;
    result->fpcr = cpu.fpcr; result->fpsr = cpu.fpsr;
    memcpy(result->bytes, data, sizeof data);
    memcpy(result->accesses, accesses, sizeof accesses);
    result->count = access_count;
}

static uint32_t single(int load, unsigned size, unsigned rt, unsigned rn, int offset) {
    uint32_t base = size << 30 | 0x38000000u | (uint32_t)load << 22 | rn << 5 | rt;
    assert(offset >= -256 && offset <= 255);
    return base | ((uint32_t)offset & 511) << 12;
}

static void compare(const char *name, const uint32_t *program, unsigned count,
    uint64_t base, int readonly, int code_data) {
    static Result baseline, optimized;
    for (int flat = 0; flat <= 1; flat++) {
        hv_knob[HV_K_TEST2] = flat;
        for (int level = 0; level <= 1; level++) {
            for (int warm = 0; warm <= 1; warm++) {
                hv_knob[HV_K_STACK_WINDOW] = 0;
                hv_knob[HV_K_NATIVE_MAP] = 0;
                hv_knob[HV_K_CROSS_PAGE] = 0;
                run(program, count, base, -1, level, warm, readonly, code_data, &baseline);
                hv_knob[HV_K_STACK_WINDOW] = 1;
                hv_knob[HV_K_NATIVE_MAP] = 1;
                hv_knob[HV_K_CROSS_PAGE] = 2;
                run(program, count, base, 0, level, warm, readonly, code_data, &optimized);
                if (memcmp(&baseline, &optimized, sizeof baseline)) {
                    fprintf(stderr, "FAIL %s flat=%d EL%d warm=%d base=%llx pc=%llx/%llx esr=%llx/%llx\n",
                        name, flat, level, warm, (unsigned long long)base,
                        (unsigned long long)baseline.pc, (unsigned long long)optimized.pc,
                        (unsigned long long)baseline.esr, (unsigned long long)optimized.esr);
                    abort();
                }
                assert(optimized.reason == HV_EXIT_HALT);
                if (!mapping && !readonly && !code_data &&
                    base == DATA_PA + 64 && (strstr(name, "adjacent") || !strcmp(name, "stack accesses")))
                    assert(optimized.pc == CODE_PA + count * 4);
                if (mapping) {
                    int fault = -1;
                    for (unsigned i = 0; i + 1 < count; i++) {
                        HvMemOp op;
                        if (hv_mem_decode(program[i], &op)) continue;
                        uint64_t first = base + op.imm, last = first + op.bytes - 1;
                        int second_page = first < DATA_PA + DATA_BYTES && last >= DATA_PA + 4096;
                        if ((mapping == 6 && first < DATA_PA + 4096) || (mapping == 3 && second_page) || (op.store &&
                            ((mapping == 2 && second_page) || (mapping == 4 && first < DATA_PA + 4096)))) {
                            fault = (int)i;
                            break;
                        }
                    }
                    assert(optimized.pc == (fault < 0 ? CODE_PA + count * 4 : level ? 0x11200 : 0x11400));
                    if (fault >= 0) assert(optimized.elr == CODE_PA + (unsigned)fault * 4);
                }
            }
        }
    }
    printf("PASS: %s\n", name);
    hv_knob[HV_K_TEST2] = 0;
}

static void correctness(void) {
    uint32_t program[32];
    const unsigned targets[] = {1, 6, 7, 15, 18, 28, 31, 2};
    for (int load = 0; load <= 1; load++) {
        for (unsigned size = 0; size <= 3; size++) {
            for (unsigned i = 0; i < 8; i++) program[i] = single(load, size, targets[i], 0, (int)(i * (1u << size)));
            program[8] = 0x14000001;
            compare(load ? "adjacent scalar loads and stolen destinations" : "adjacent scalar stores and XZR",
                program, 9, DATA_PA + 64, 0, 0);
            compare("unaligned page crossing", program, 9, DATA_PA + 4093, 0, 0);
            compare("unmapped following page and precise partial effects", program, 9, DATA_PA + DATA_BYTES - 4, 0, 0);
            compare("ordered MMIO callbacks", program, 9, DEVICE_PA, 0, 0);
            compare("read-only RAM", program, 9, DATA_PA + 64, 1, 0);
            compare("code-page write barrier", program, 9, DATA_PA + 64, 0, 1);
        }
    }
    for (int load = 0; load <= 1; load++) {
        for (unsigned i = 0; i < 4; i++)
            program[i] = 0xa9000000u | (uint32_t)load << 22 | i * 2 << 15 |
                targets[i + 1] << 10 | targets[i] << 0;
        program[4] = 0x14000001;
        compare("adjacent pairs", program, 5, DATA_PA + 64, 0, 0);
        compare("pairs across a page", program, 5, DATA_PA + 4080, 0, 0);
        compare("pair MMIO ordering", program, 5, DEVICE_PA, 0, 0);
        for (unsigned i = 0; i < 4; i++) program[i] = 0x3d800000u | (uint32_t)load << 22 | i << 10 | (i + 1);
        compare("adjacent SIMD vectors", program, 5, DATA_PA + 64, 0, 0);
    }
    /* A later base write must end reuse; a different base must start a new range. */
    uint32_t changed[] = {0xf9400001, 0xf9400400, 0xf9400002, 0x14000001};
    compare("load overwrites its own base", changed, 4, DATA_PA + 64, 0, 0);
    uint32_t changed_pair[] = {0xf9400001, 0xa9400800, 0xf9400003, 0x14000001};
    compare("pair overwrites its own base", changed_pair, 4, DATA_PA + 64, 0, 0);
    uint32_t replacement[] = {0xf9400001, 0xf9400022, 0xf9400423, 0x14000001};
    compare("discarded singleton before a new group", replacement, 4, DATA_PA + 64, 0, 0);
    uint32_t barrier[] = {0xf9400001, 0xd5033bbf, 0xf9400402, 0xf9400803, 0x14000001};
    compare("memory barrier ends reuse", barrier, 5, DATA_PA + 64, 0, 0);
    uint32_t mixed[] = {0xf9400001, 0xf9000402, 0xf9000803, 0xf9400c04, 0x14000001};
    compare("adjacent mixed reads and writes", mixed, 5, DATA_PA + 64, 0, 0);
    uint32_t separated[] = {0xf9400001, 0x91000529, 0xf9000401, 0x91000529,
        0xf9400402, 0xab010129, 0xf9000802, 0x14000001};
    compare("mapped memory range across integer instructions", separated, 8, DATA_PA + 64, 0, 0);
    compare("separated MMIO preserves arithmetic and callback order", separated, 8, DEVICE_PA, 0, 0);
    compare("separated mixed reads before ROM writes", separated, 8, DATA_PA + 64, 1, 0);
    compare("separated accesses preserve code-page barriers", separated, 8, DATA_PA + 64, 0, 1);
    mapping = 3;
    compare("separated range fault preserves earlier arithmetic", separated, 8, DATA_PA + 4093, 0, 0);
    mapping = 0;
    uint32_t scratch_gap[] = {0xf9400001, 0x910004c6, 0x910004c6, 0xf9400402,
        0x9100079c, 0x9100079c, 0xf9400803, 0x14000001};
    compare("register mapping ends persistent memory base reuse", scratch_gap, 8, DATA_PA + 64, 0, 0);
    uint32_t base_gap[] = {0xf9400001, 0x91002000, 0xf9400402, 0x14000001};
    compare("integer base change starts a new memory range", base_gap, 4, DATA_PA + 64, 0, 0);
    uint32_t stack_gap[] = {0xf94003e1, 0x910043ff, 0xf94003e2, 0x14000001};
    compare("SP change ends persistent memory range reuse", stack_gap, 4, DATA_PA + 64, 0, 0);
    uint32_t aliases[] = {single(1, 3, 6, 0, 0), single(0, 3, 6, 0, 8),
        single(1, 3, 7, 0, 8), single(0, 3, 7, 0, 16),
        single(1, 3, 15, 0, 16), single(0, 3, 15, 0, 24), 0x14000001};
    compare("adjacent mixed accesses preserve read-after-write aliases", aliases, 7, DATA_PA + 64, 0, 0);
    compare("mixed read-before-write on ROM", aliases, 7, DATA_PA + 64, 1, 0);
    compare("mixed accesses preserve code-page barriers", aliases, 7, DATA_PA + 64, 0, 1);
    compare("mixed MMIO preserves every read and write in order", aliases, 7, DEVICE_PA, 0, 0);
    uint32_t writeback[] = {0xf8408401, 0xf9400402, 0xf9400803, 0x14000001};
    compare("post-index writeback ends reuse", writeback, 4, DATA_PA + 64, 0, 0);
    uint32_t ordered[] = {0xf9400001, 0xf9400402, 0xc8dffc03, 0xf9400804, 0xf9400c05, 0x14000001};
    compare("acquire load separates adjacent runs", ordered, 6, DATA_PA + 64, 0, 0);
    uint32_t signed_loads[] = {0xb9800001, 0xb9800406, 0xb9800807, 0x14000001};
    compare("adjacent sign-extending loads", signed_loads, 4, DATA_PA + 64, 0, 0);
    uint32_t descending[] = {single(1, 3, 1, 0, 16), single(1, 3, 6, 0, 0),
        single(1, 3, 7, 0, -16), 0x14000001};
    compare("adjacent descending and negative offsets", descending, 4, DATA_PA + 64, 0, 0);
    uint32_t offsets[] = {single(1, 3, 1, 0, 0), single(1, 0, 2, 0, -1),
        single(1, 3, 3, 0, 255), 0x14000001};
    compare("unencodable mixed offsets retain the ordinary path", offsets, 4, DATA_PA + 512, 0, 0);
    uint32_t mixed_pair[] = {0xa9400801, single(1, 0, 3, 0, -1), 0x14000001};
    compare("unaligned pair displacement retains the ordinary path", mixed_pair, 3, DATA_PA + 512, 0, 0);
    for (unsigned i = 0; i < 8; i++) program[i] = single(1, 3, targets[i], 31, (int)i * 8);
    program[8] = 0x14000001;
    compare("stack accesses", program, 9, DATA_PA + 64, 0, 0);
    for (unsigned i = 0; i < 24; i++) program[i] = single(1, 3, targets[i % 8], 0, (int)i * 8);
    program[24] = 0x14000001;
    compare("long runs split after eight accesses", program, 25, DATA_PA + 64, 0, 0);
    for (mapping = 1; mapping <= 4; mapping++) {
        for (int load = 0; load <= 1; load++) {
            for (unsigned i = 0; i < 8; i++) program[i] = single(load, 3, targets[i], 0, (int)i * 8);
            program[8] = 0x14000001;
            compare("MMU mappings and page permissions", program, 9, DATA_PA + 64, 0, 0);
            compare("MMU cross-page effects and exact faulting PC", program, 9, DATA_PA + 4080, 0, 0);
        }
        compare("mixed access permissions preserve the first failing instruction", aliases, 7, DATA_PA + 64, 0, 0);
        compare("mixed page crossings retain effects before the fault", aliases, 7, DATA_PA + 4080, 0, 0);
    }
    mapping = 0;
}

static void benchmark(void) {
    uint32_t program[19];
    for (int load = 0; load <= 2; load++) {
        uint64_t baseline_hot = 0, baseline_cold = 0;
        for (unsigned i = 0; i < 8; i++) program[i] = single(load == 2 ? !(i & 1) : load, 3, i + 1, 0, (int)i * 8);
        program[8] = 0xf100054a; /* subs x10, x10, #1 */
        program[9] = 0x54fffee1; /* b.ne -36 bytes, to first access */
        program[10] = 0x14000001;
        for (int mode = -1; mode <= 1; mode++) {
            hv_knob[HV_K_STACK_WINDOW] = mode >= 0;
            hv_flush_blocks(&machine);
            hv_knob[HV_K_GROUPS] = mode;
            machine.ram[1].readonly = 0;
            machine.ram[1].code_pages[0] = 0;
            memcpy(code_page, program, 11 * 4);
            hv_cpu_reset(&cpu, &machine);
            cpu.pc = CODE_PA;
            cpu.sp = DATA_PA + 4096;
            cpu.x[0] = DATA_PA + 64;
            cpu.x[10] = 500000;
            machine.stop_pc = CODE_PA + 11 * 4;
            machine.stop_pc2 = ~0ull;
            machine.stats_interval = 3600;
            uint64_t helpers = machine.stats.helper[HV_OP_MEM];
            uint64_t hot = machine.stats.words_inline, cold = machine.stats.words_ool;
            uint64_t pool = machine.stats.words_pool, start = hv_host_counter();
            int reason = hv_run(&cpu);
            uint64_t elapsed = hv_host_counter() - start;
            assert(reason == HV_EXIT_HALT && !cpu.x[10]);
            uint64_t hot_words = machine.stats.words_inline - hot;
            uint64_t cold_words = machine.stats.words_ool - cold + machine.stats.words_pool - pool;
            if (mode < 0) { baseline_hot = hot_words; baseline_cold = cold_words; }
            if (!mode) assert(hot_words < baseline_hot && cold_words < baseline_cold);
            printf("BENCH %s %s: %.3f ms, %llu hot words, %llu cold+pool words, %llu helpers\n",
                load == 2 ? "mixed" : load ? "load" : "store", mode < 0 ? "baseline" : mode ? "legacy" : "adjacent",
                elapsed / 24000.0, (unsigned long long)hot_words, (unsigned long long)cold_words,
                (unsigned long long)(machine.stats.helper[HV_OP_MEM] - helpers));
        }
    }
}

static void mapped_range_benchmark(void) {
    uint32_t program[19];
    for (unsigned i = 0; i < 8; i++) {
        program[2 * i] = single(1, 3, 1, 0, (int)i * 8);
        program[2 * i + 1] = 0x91000529;
    }
    program[16] = 0xf100054a;
    program[17] = 0x54fffde1;
    program[18] = 0x14000001;
    uint64_t words[2];
    for (int enabled = 0; enabled < 2; enabled++) {
        hv_flush_blocks(&machine);
        hv_knob[HV_K_NATIVE_MAP] = enabled;
        hv_knob[HV_K_GROUPS] = 0;
        memcpy(code_page, program, sizeof program);
        hv_cpu_reset(&cpu, &machine);
        cpu.pc = CODE_PA;
        cpu.sp = cpu.sp_el1 = DATA_PA + 4096;
        cpu.x[0] = DATA_PA + 64;
        cpu.x[9] = 0;
        cpu.x[10] = 300000;
        machine.stop_pc = CODE_PA + sizeof program;
        machine.stop_pc2 = ~0ull;
        machine.stats_interval = 3600;
        uint64_t before = machine.stats.words_inline, start = hv_host_counter();
        assert(hv_run(&cpu) == HV_EXIT_HALT && !cpu.x[10] && cpu.x[9] == 2400000);
        words[enabled] = machine.stats.words_inline - before;
        printf("BENCH separated memory map=%d: %.3f ms, %llu hot words\n",
            enabled, (hv_host_counter() - start) / 24000.0, (unsigned long long)words[enabled]);
    }
    assert(words[1] < words[0]);
}
static void window_correctness(void) {
    uint32_t program[17];
    const unsigned targets[] = {1, 6, 7, 15, 18, 28, 31, 2};
    for (unsigned size = 0; size <= 3; size++) {
        for (unsigned i = 0; i < 8; i++) {
            program[i * 2] = single(1, size, targets[i], 31, (int)(i * (1u << size)));
            program[i * 2 + 1] = 0x91000529; /* add x9, x9, #1: no adjacent group */
        }
        program[16] = 0x14000001;
        compare("read window with separated scalar loads", program, 17, DATA_PA + 64, 0, 0);
        compare("read window crossing a page", program, 17, DATA_PA + 4093, 0, 0);
        compare("read window MMIO fallback", program, 17, DEVICE_PA, 0, 0);
        mapping = 3;
        compare("read window precise cross-page fault", program, 17, DATA_PA + 4093, 0, 0);
        mapping = 0;
    }
    uint32_t signed_loads[] = {0xb98003e1, 0x91000529, 0xb98007e6, 0x91000529,
        0xb9800be7, 0x14000001};
    compare("read window sign extension", signed_loads, 6, DATA_PA + 64, 0, 0);
    uint32_t indexed[] = {0xd280010b, 0xf86b6806, 0x91000529, 0xf86b6807, 0x14000001};
    compare("read window register offset", indexed, 5, DATA_PA + 64, 0, 0);
    uint32_t tail[] = {0xf94003e1, 0x91000529, 0xf94003e2, 0x14000001};
    compare("read window exact page tail", tail, 4, DATA_PA + 4088, 0, 0);
    uint32_t stack[] = {0xf94003e6, 0x91000529, 0xf94007e7, 0x14000001};
    compare("read window stack", stack, 4, DATA_PA + 64, 0, 0);
    const uint32_t wide_stack[] = {
        0x3dc003e0, /* ldr q0,[sp] */
        0xa94073e6, /* ldp x6,x28,[sp] */
        0xad4007e0  /* ldp q0,q1,[sp] */
    };
    for (unsigned i = 0; i < sizeof wide_stack / sizeof *wide_stack; i++) {
        uint32_t wide[] = {wide_stack[i], 0x91000529, wide_stack[i], 0x14000001};
        compare("stack pair/SIMD read window", wide, 4, DATA_PA + 64, 0, 0);
        compare("stack pair/SIMD exact page tail", wide, 4, DATA_PA + 4080, 0, 0);
        compare("stack pair/SIMD cross page", wide, 4, DATA_PA + 4093, 0, 0);
        mapping = 3;
        compare("stack pair/SIMD precise second-page fault", wide, 4, DATA_PA + 4093, 0, 0);
        mapping = 0;
        compare("stack pair/SIMD MMIO", wide, 4, DEVICE_PA, 0, 0);
    }
    uint32_t descending[] = {0xf94003e6, 0x14000001, single(1, 3, 7, 31, -8), 0x14000001};
    mapping = 6;
    compare("warm stack window before page with absent predecessor", descending, 4, DATA_PA + 4096, 0, 0);
    descending[2] = single(1, 3, 7, 31, -1);
    compare("warm stack window straddles absent predecessor", descending, 4, DATA_PA + 4096, 0, 0);
    mapping = 0;
}

static void invalidate_window(int kind) {
    switch (kind) {
    case 0: hv_tlb_flush(&cpu); break;
    case 1: hv_tlb_flush_va(&cpu, DATA_PA); break;
    case 2: hv_tlb_flush_user(&cpu); break;
    case 3: hv_tlb_flush_user_range(&cpu, DATA_PA, 4096); break;
    case 4: hv_tlb_flush_va_asid(&cpu, DATA_PA, -1); break;
    case 5: assert(hv_tlbi_drop_remote_va(&cpu, DATA_PA, -1) == 1); break;
    }
}

static void window_invalidation_tests(void) {
    uint32_t program[] = {0xf94003e1, 0x14000001};
    static Result result;
    hv_knob[HV_K_STACK_WINDOW] = 1;
    mapping = 1;
    for (int layout = 0; layout < 2; layout++) {
        hv_knob[HV_K_TLBT] = layout;
        for (int level = 0; level < 2; level++) {
            for (int kind = 0; kind < 6; kind++) {
                run(program, 2, DATA_PA + 64, 0, level, 1, 0, 0, &result);
                assert(cpu.read_window[level] == hv_tlb_ent(&cpu, DATA_PA >> 12, level));
                uint64_t *pte = &tables[1536 + DATA_PA / 4096];
                *pte += 4096;
                invalidate_window(kind);
                cpu.pc = CODE_PA;
                assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc);
                uint64_t expected;
                memcpy(&expected, data + 4096 + 64, 8);
                assert(cpu.x[1] == expected);
                *pte = 0;
                invalidate_window(kind);
                cpu.pc = CODE_PA;
                assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc2);
                assert(cpu.elr_el1 == CODE_PA && cpu.x[1] == expected);
            }
        }
    }
    hv_knob[HV_K_TLBT] = 1;
    run(program, 2, DATA_PA + 64, 0, 1, 1, 0, 0, &result);
    cpu.pstate_extra |= HV_PSTATE_PAN;
    cpu.pc = CODE_PA;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc2);
    assert(cpu.elr_el1 == CODE_PA); /* EL1's warm window must not bypass PAN. */
    tables[1536 + DATA_PA / 4096] &= ~(1ull << 6); /* kernel-only page */
    hv_tlb_flush_va(&cpu, DATA_PA);
    cpu.pc = CODE_PA;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc);
    /* The first read after restoring permissions must already rebuild its window. */
    assert(cpu.read_window[2] == hv_tlb_ent(&cpu, DATA_PA >> 12, 2));
    cpu.el = cpu.spsel = 0;
    cpu.pc = CODE_PA;
    machine.stop_pc2 = 0x11400;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc2);
    assert(cpu.elr_el1 == CODE_PA); /* Kernel's window cannot grant EL0 access. */
    hv_flush_blocks(&machine);
    *(uint32_t *)code_page = 0xf8400be1; /* ldtr x1, [sp]: EL0 permission at EL1 */
    cpu.el = cpu.spsel = 1;
    cpu.pstate_extra = 0;
    cpu.pc = CODE_PA;
    machine.stop_pc2 = 0x11200;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc2 && cpu.elr_el1 == CODE_PA);
    for (int range = 0; range < 2; range++) {
        run(program, 2, DATA_PA + 64, 0, 1, 1, 0, 0, &result);
        cpu.ttbr1_el1 = PT_PA;
        cpu.tcr_el1 = 16 | 16u << 16 | 2u << 30 | 5ull << 32;
        cpu.sp |= 0xffff000000000000ull;
        hv_tlb_flush(&cpu);
        cpu.pc = CODE_PA;
        assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc);
        assert(cpu.read_window[1] == hv_tlb_ent(&cpu, DATA_PA >> 12, 1));
        tables[1536 + DATA_PA / 4096] += 4096;
        if (range) hv_tlb_flush_kernel_range(&cpu, cpu.sp & ~4095ull, 32ull << 20);
        else hv_tlb_flush_kernel(&cpu);
        cpu.pc = CODE_PA;
        assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc);
        uint64_t expected;
        memcpy(&expected, data + 4096 + 64, 8);
        assert(cpu.x[1] == expected);
    }
    mapping = 0;
    puts("PASS: read windows follow full/page/user/kernel/range/ASID/remote invalidation in both TLB layouts and enforce EL/PAN/LDTR");
}

static void window_benchmark(void) {
    uint32_t program[19];
    for (int pattern = 0; pattern < 3; pattern++) {
        uint64_t baseline_hot = 0, baseline_cold = 0;
        for (unsigned i = 0; i < 8; i++) {
            unsigned base = pattern == 2 ? 0 : 31;
            if (pattern && (i & 1)) base = 11;
            program[i * 2] = single(1, 3, i + 1, base, (int)i * 8);
            program[i * 2 + 1] = 0x91000529;
        }
        program[16] = 0xf100054a;
        program[17] = 0x54fffde1; /* b.ne -68 bytes */
        program[18] = 0x14000001;
        for (int enabled = 0; enabled < 2; enabled++) {
            hv_knob[HV_K_STACK_WINDOW] = enabled;
            hv_knob[HV_K_GROUPS] = 0;
            hv_flush_blocks(&machine);
            hv_cpu_reset(&cpu, &machine);
            memcpy(code_page, program, sizeof program);
            cpu.pc = CODE_PA;
            cpu.x[0] = DATA_PA + 64;
            cpu.x[11] = DATA_PA + 4096 + 64;
            cpu.x[10] = 500000;
            cpu.sp = DATA_PA + 64;
            machine.stop_pc = CODE_PA + sizeof program;
            machine.stop_pc2 = ~0ull;
            machine.stats_interval = 3600;
            uint64_t hot = machine.stats.words_inline, cold = machine.stats.words_ool;
            uint64_t pool = machine.stats.words_pool, start = hv_host_counter();
            assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[10] == 0);
            uint64_t elapsed = hv_host_counter() - start;
            hot = machine.stats.words_inline - hot;
            cold = machine.stats.words_ool - cold + machine.stats.words_pool - pool;
            if (!enabled) { baseline_hot = hot; baseline_cold = cold; }
            else if (pattern == 2) assert(hot == baseline_hot && cold == baseline_cold);
            else assert(hot < baseline_hot);
            printf("BENCH window %s enabled=%d: %.3f ms, %llu hot words, %llu cold+pool words\n",
                pattern == 2 ? "heap alternating pages" : pattern ? "stack/heap alternating pages" : "stack same page",
                enabled, elapsed / 24000.0, (unsigned long long)hot, (unsigned long long)cold);
        }
    }
    hv_knob[HV_K_STACK_WINDOW] = 1;
}

static void cross_page_tests(void) {
    uint32_t program[3];
    for (int layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned variant = 0; variant < 6; variant++) {
            unsigned bytes = variant < 3 ? 2u << variant : variant == 3 ? 16 : 32;
            for (int load = 0; load < 2; load++) {
                uint32_t op = variant < 3 ? single(load, variant + 1, 18, 0, 0) :
                    variant == 3 ? 0xa9007006u | (uint32_t)load << 22 : /* stp/ldp x6,x28,[x0] */
                    variant == 4 ? 0xad000400u | (uint32_t)load << 22 : /* stp/ldp q0,q1,[x0] */
                    0x3d800000u | (uint32_t)load << 22; /* str/ldr q0,[x0] */
                if (variant == 5) bytes = 16;
                program[0] = program[1] = op;
                program[2] = 0x14000001;
                for (unsigned offset = 1; offset < bytes; offset++) {
                    mapping = 1;
                    compare("two live contiguous pages", program, 3, DATA_PA + 4096 - offset, 0, 0);
                    if (offset == 1 || offset == bytes / 2 || offset == bytes - 1) {
                        mapping = 5;
                        compare("two live noncontiguous pages", program, 3, DATA_PA + 4096 - offset, 0, 0);
                    }
                }
                for (mapping = 2; mapping <= 6; mapping++)
                    compare("cross-page permission/fault/remapping", program, 3, DATA_PA + 4093, 0, 0);
                mapping = 1;
                compare("cross-page ROM", program, 3, DATA_PA + 4093, 1, 0);
                compare("cross-page code write barrier", program, 3, DATA_PA + 4093, 0, 1);
                mapping = 0;
                compare("cross-page MMIO", program, 3, DEVICE_PA + 4093, 0, 0);
            }
        }
    }
    hv_tlb_tmajor = 1;
    mapping = 1;
    /* Prewarm both entries, then count complete memory helper round trips. */
    uint32_t loop[] = {0xd281a80a, 0xf2a0006a, /* mov x10,#200000 */
        0xf8400001, 0xf100054a, 0x54ffffc1, 0x14000001};
    static Result result[3];
    uint64_t helpers[3];
    uint64_t hot_words[3], cold_words[3];
    for (unsigned separated = 0; separated < 2; separated++) {
        mapping = separated ? 5 : 1;
        for (int enabled = 0; enabled < 3; enabled++) {
            hv_knob[HV_K_CROSS_PAGE] = enabled;
            hv_knob[HV_K_STACK_WINDOW] = 0;
            machine.stats_interval = 3600;
            uint64_t before = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
            uint64_t hot = machine.stats.words_inline;
            uint64_t cold = machine.stats.words_ool + machine.stats.words_pool;
            uint64_t start = hv_host_counter();
            run(loop, 6, DATA_PA + 4093, -1, 1, 2, 0, 0, &result[enabled]);
            helpers[enabled] = cpu.pc_state->perf.helper_calls[HV_OP_MEM] - before;
            hot_words[enabled] = machine.stats.words_inline - hot;
            cold_words[enabled] = machine.stats.words_ool + machine.stats.words_pool - cold;
            assert(!result[enabled].x[10]);
            printf("BENCH cross-page separated=%u enabled=%d time_ms=%.3f complete_helpers=%llu hot_words=%llu cold_pool_words=%llu\n",
                separated, enabled, (hv_host_counter() - start) / 24000.0, (unsigned long long)helpers[enabled],
                (unsigned long long)hot_words[enabled], (unsigned long long)cold_words[enabled]);
        }
        assert(!memcmp(result, result + 1, sizeof result[0]));
        assert(!memcmp(result, result + 2, sizeof result[0]));
        assert(helpers[0] == 200000 && helpers[1] == (separated ? 200000 : 0) && helpers[2] == 0);
        assert(hot_words[0] == hot_words[1] && hot_words[1] == hot_words[2]);
    }
    mapping = 1;
    /* Reuse the translated cross-page load after each page loses permission. */
    for (unsigned page = 0; page < 2; page++) {
        run(loop, 6, DATA_PA + 4093, -1, 1, 2, 0, 0, &result[1]);
        tables[1536 + DATA_PA / 4096 + page] = 0;
        hv_tlb_flush_va(&cpu, DATA_PA + page * 4096);
        cpu.pc = CODE_PA;
        assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == 0x11200);
        assert(cpu.elr_el1 == CODE_PA + 8 && cpu.far_el1 == DATA_PA + 4093 + (page ? 3 : 0));
    }
    machine.stats_interval = 0;
    mapping = 0;
    hv_knob[HV_K_STACK_WINDOW] = 1;
    puts("PASS: cross-page scalar/pair/SIMD guards, two TLB layouts, precise faults and 200000 helper-free warm loads");
}

static void split_operand_tests(void) {
    static Result baseline[32][2], optimized;
    unsigned checks = 0;
    const unsigned registers[] = {0, 6, 7, 15, 18, 28, 30, 31};
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned index = 0; index < sizeof registers / sizeof *registers; index++)
            for (unsigned variant = 0; variant < 8; variant++)
                for (unsigned load = 0; load < 2; load++) {
                    unsigned rt = registers[index], rt2 = registers[(index + 3) % 8];
                    uint32_t insn;
                    unsigned bytes;
                    if (variant < 3) {
                        insn = single(load, variant + 1, rt, 0, 0);
                        bytes = 2u << variant;
                        if (load && variant < 2) insn = (insn & ~(3u << 22)) | 2u << 22;
                    } else if (variant == 3) {
                        insn = (load ? 0x69400000u : 0x29000000u) | rt2 << 10 | rt;
                        bytes = 8; /* LDPSW / STP W */
                    } else if (variant == 4) {
                        insn = 0xa9000000u | load << 22 | rt2 << 10 | rt;
                        bytes = 16;
                    } else {
                        insn = variant == 5 ? 0x3d80001fu : variant == 6 ? 0x6d007c1eu : 0xad007c1eu;
                        insn |= load << 22;
                        bytes = variant == 5 ? 16 : variant == 6 ? 16 : 32;
                    }
                    /* SP is a different base and tests the read-window continuation. */
                    if (index & 1) insn |= 31u << 5;
                    uint32_t program[] = {insn, 0x14000001};
                    mapping = 5;
                    for (unsigned enabled = 0; enabled < 2; enabled++) {
                        hv_knob[HV_K_CROSS_PAGE] = enabled ? 2 : 0;
                        hv_flush_blocks(&machine);
                        reuse_blocks = 1; /* same instruction, VA and state variants for all offsets */
                        for (unsigned offset = 1; offset < bytes; offset++)
                            for (unsigned level = 0; level < 2; level++) {
                                uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                                run(program, 2, DATA_PA + 4096 - offset, -1, level, 2, 0, 0,
                                    enabled ? &optimized : &baseline[offset][level]);
                                if (enabled) {
                                    assert(!memcmp(&baseline[offset][level], &optimized, sizeof optimized));
                                    assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
                                    checks++;
                                }
                            }
                        reuse_blocks = 0;
                    }
                }
        for (unsigned variant = 0; variant < 3; variant++) {
            unsigned rt = variant == 2 ? 31 : 18;
            uint32_t target = DATA_PA + 4092;
            uint32_t insn = (variant == 0 ? 0x58000000u : variant == 1 ? 0x98000000u : 0x9c000000u) |
                ((target - CODE_PA) / 4) << 5 | rt; /* LDR X / LDRSW / LDR Q literal */
            uint32_t program[] = {insn, 0x14000001};
            mapping = 5;
            hv_knob[HV_K_CROSS_PAGE] = 0;
            run(program, 2, DATA_PA + 4093, -1, 1, 2, 0, 0, &baseline[0][0]);
            hv_knob[HV_K_CROSS_PAGE] = 2;
            uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
            run(program, 2, DATA_PA + 4093, -1, 1, 2, 0, 0, &optimized);
            assert(!memcmp(&baseline[0][0], &optimized, sizeof optimized));
            /* LDRSW is four bytes and ends exactly at the page boundary. */
            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
            checks++;
        }
    }
    mapping = 0;
    hv_tlb_tmajor = 1;
    printf("PASS: %u helper-free split scalar/sign/pair/Q31/borrowed/SP operand checks\n", checks);
}

static void *split_reader(void *opaque) {
    HvCpu *other = opaque;
    assert(hv_run(other) == HV_EXIT_HALT);
    return NULL;
}

static void split_parallel_test(int structure) {
    static HvCpu other;
    static Result warm[2];
    uint32_t program[] = {0xad407c1eu, 0xf100054a, 0x54ffffc1, 0x14000001}; /* LDP Q30,Q31; SUBS; B.NE */
    if (structure) program[0] = 0x4c40001fu; /* LD4 {V31.16B,V0.16B,V1.16B,V2.16B} */
    uint32_t prepare[] = {program[0], program[3]};
    mapping = 5;
    for (unsigned i = 0; i < 2; i++)
        run(prepare, 2, DATA_PA + 4093 - i * 16, -1, 1, 2, 0, 0, &warm[i]);
    hv_flush_blocks(&machine);
    memcpy(code_page, program, sizeof program);
    machine.stop_pc = CODE_PA + sizeof program;
    for (unsigned i = 0; i < 2; i++) {
        HvCpu *c = i ? &other : &cpu;
        hv_cpu_reset_index(c, &machine, i);
        c->pc = CODE_PA;
        c->sp = DATA_PA + 256 + i * 128;
        c->x[0] = DATA_PA + 4093 - i * 16;
        c->x[10] = 20000;
        c->cpacr_el1 = 3u << 20;
        c->tcr_el1 = 16 | 1u << 23 | 5ull << 32;
        c->ttbr0_el1 = PT_PA;
        c->mair_el1 = 0xff;
        c->sctlr_el1 |= 1;
        memcpy(c->v, warm[i].v, sizeof c->v);
        uint64_t pa;
        assert(!hv_mmu_access(c, DATA_PA + 4093, HV_ACC_READ, 1, &pa));
        assert(!hv_mmu_access(c, DATA_PA + 4096, HV_ACC_READ, 1, &pa));
    }
    uint64_t before[2] = {cpu.pc_state->perf.helper_calls[HV_OP_MEM], other.pc_state->perf.helper_calls[HV_OP_MEM]};
    pthread_t threads[2];
    assert(!pthread_create(&threads[0], NULL, split_reader, &cpu));
    assert(!pthread_create(&threads[1], NULL, split_reader, &other));
    for (unsigned i = 0; i < 2; i++) {
        assert(!pthread_join(threads[i], NULL));
        HvCpu *c = i ? &other : &cpu;
        assert(!c->x[10] && !memcmp(c->v, warm[i].v, sizeof c->v));
        assert(c->pc_state->perf.helper_calls[HV_OP_MEM] == before[i]);
        assert(c->cross_vector_buffer == c->pc_state->cross_vector_buffer);
    }
    assert(cpu.cross_vector_buffer != other.cross_vector_buffer);
    machine.cpus[1] = NULL;
    machine.ncpus = 1;
    mapping = 0;
    printf("PASS: two concurrent vCPUs keep %s split buffers and Q31 private across 40000 loads from different addresses\n",
        structure ? "64-byte structure" : "pair");
}

static void split_pressure_tests(int structure) {
    uint32_t program[HV_MAX_BLOCK_INSNS];
    static Result baseline, optimized;
    for (unsigned i = 0; i < HV_MAX_BLOCK_INSNS; i++)
        program[i] = structure ? 0x4c00001fu : 0xad007c1eu; /* ST4 V31,V0,V1,V2 / STP Q30,Q31 */
    for (unsigned flat = 0; flat < 2; flat++) {
        hv_knob[HV_K_TEST2] = (int)flat;
        mapping = 5;
        for (int groups = -1; groups <= 0; groups++) {
            hv_knob[HV_K_CROSS_PAGE] = 0;
            run(program, HV_MAX_BLOCK_INSNS, DATA_PA + 4093, groups, 1, 2, 0, 0, &baseline);
            hv_knob[HV_K_CROSS_PAGE] = 2;
            uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
            run(program, HV_MAX_BLOCK_INSNS, DATA_PA + 4093, groups, 1, 2, 0, 0, &optimized);
            assert(!memcmp(&baseline, &optimized, sizeof baseline));
            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
        }
    }
    hv_knob[HV_K_TEST2] = 0;
    mapping = 0;
    printf("PASS: 128 split SIMD-%s stores fit both flat and split JIT block buffers\n",
        structure ? "structure" : "pair");
}

static void split_revocation_tests(void) {
    static Result warm;
    static HvCpu saved;
    static uint8_t before[DATA_BYTES], expected[DATA_BYTES];
    for (unsigned store = 0; store < 2; store++)
        for (unsigned page = 0; page < 2; page++) {
            uint32_t op = 0xad007c1eu | (store ? 0 : 1u << 22); /* STP/LDP Q30,Q31 */
            uint32_t program[] = {op, 0x14000001};
            mapping = 5;
            run(program, 2, DATA_PA + 4093, -1, 1, 2, 0, 0, &warm);
            cpu.pc = CODE_PA;
            /* Change the would-be stored bytes to expose partial writes after
               a second-page fault, rather than storing the same value again. */
            cpu.v[30] ^= ~(__uint128_t)0;
            cpu.v[31] ^= ~(__uint128_t)0;
            tables[1536 + DATA_PA / 4096 + page] = 0;
            hv_tlb_flush_va(&cpu, DATA_PA + page * 4096);
            memcpy(&saved, &cpu, sizeof cpu);
            memcpy(before, data, sizeof before);
            assert(hv_mem_emulate(&cpu, op, CODE_PA) == 1);
            memcpy(expected, data, sizeof expected);
            uint64_t far = cpu.far_el1, esr = cpu.esr_el1, elr = cpu.elr_el1;
            __uint128_t vectors[32];
            memcpy(vectors, cpu.v, sizeof vectors);
            memcpy(&cpu, &saved, sizeof cpu);
            memcpy(data, before, sizeof before);
            assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == 0x11200);
            assert(cpu.far_el1 == far && cpu.esr_el1 == esr && cpu.elr_el1 == elr);
            assert(!memcmp(data, expected, sizeof expected) && !memcmp(cpu.v, vectors, sizeof vectors));
        }
    mapping = 0;
    puts("PASS: cached split loads/stores fall back after either page revokes, with exact FAR/ESR/ELR and partial writes");
}

static int split_writer_done;
static void *split_writer(void *opaque) {
    assert(hv_run(opaque) == HV_EXIT_HALT);
    __atomic_store_n(&split_writer_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void split_aligned_store_test(void) {
    static Result warm;
    uint32_t store = 0xa9000801u; /* STP X1,X2,[X0] */
    uint32_t prepare[] = {store, 0x14000001};
    mapping = 5;
    run(prepare, 2, DATA_PA + 4088, -1, 1, 2, 0, 0, &warm);
    hv_flush_blocks(&machine);
    const uint32_t loop[] = {store, 0xaa2103e1u, 0xaa0103e2u, 0xf100054au, 0x54ffff81u, 0x14000001};
    memcpy(code_page, loop, sizeof loop);
    machine.stop_pc = CODE_PA + sizeof loop;
    cpu.pc = CODE_PA;
    cpu.x[0] = DATA_PA + 4088;
    cpu.x[1] = cpu.x[2] = 0xaaaaaaaaaaaaaaaaull;
    cpu.x[10] = 100000;
    uint64_t *first = (uint64_t *)(void *)(data + 8184), *second = (uint64_t *)(void *)data;
    __atomic_store_n(first, cpu.x[1], __ATOMIC_RELAXED);
    __atomic_store_n(second, cpu.x[2], __ATOMIC_RELAXED);
    uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM], observations = 0;
    __atomic_store_n(&split_writer_done, 0, __ATOMIC_RELAXED);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, split_writer, &cpu));
    do {
        uint64_t a = __atomic_load_n(first, __ATOMIC_RELAXED), b = __atomic_load_n(second, __ATOMIC_RELAXED);
        assert((a == 0xaaaaaaaaaaaaaaaaull || a == 0x5555555555555555ull) &&
            (b == 0xaaaaaaaaaaaaaaaaull || b == 0x5555555555555555ull));
        observations++;
    } while (!__atomic_load_n(&split_writer_done, __ATOMIC_ACQUIRE));
    assert(!pthread_join(thread, NULL) && !cpu.x[10]);
    assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
    mapping = 0;
    printf("PASS: 100000 split aligned-pair stores preserve each 64-bit element (%llu observations)\n",
        (unsigned long long)observations);
}

static void cold_cross_tests(void) {
    static Result baseline, optimized;
    unsigned checks = 0;
    const uint32_t ops[] = {0x78400012, 0xf8400012, 0xf8000006,
        0x3dc0001f, 0x3d80001f, 0xa9407006, 0xa9007006, 0xad407c1e, 0xad007c1e,
        0xf84003e7, 0xad407ffe, 0xad007ffe};
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = (int)layout;
        for (unsigned index = 0; index < sizeof ops / sizeof *ops; index++) {
            uint32_t program[] = {ops[index], 0x14000001};
            for (unsigned separated = 0; separated < 2; separated++) {
                mapping = separated ? 5 : 1;
                for (unsigned level = 0; level < 2; level++)
                    for (unsigned warm = 0; warm < 3; warm++) {
                        hv_knob[HV_K_CROSS_PAGE] = 0;
                        run(program, 2, DATA_PA + 4095, -1, level, warm, 0, 0, &baseline);
                        hv_knob[HV_K_CROSS_PAGE] = 2;
                        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                        uint64_t refills = cpu.pc_state->perf.refill_successes;
                        uint64_t cross_refills = cpu.pc_state->perf.cross_refill_successes;
                        uint64_t walks = cpu.pc_state->perf.cross_refill_walks;
                        run(program, 2, DATA_PA + 4095, -1, level, warm, 0, 0, &optimized);
                        assert(!memcmp(&baseline, &optimized, sizeof baseline));
                        assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
                        assert(cpu.pc_state->perf.refill_successes == refills + (warm < 2));
                        assert(cpu.pc_state->perf.cross_refill_successes == cross_refills + (warm < 2));
                        assert(cpu.pc_state->perf.cross_refill_walks == walks + 2 - warm);
                        checks++;
                    }
            }
        }
    }
    hv_tlb_tmajor = 1;
    mapping = 0;
    printf("PASS: %u cold/one-warm/two-warm cross-page scalar/pair/SIMD/SP checks without complete helpers\n", checks);
}

static void cold_cross_repeated_test(void) {
    static Result warm;
    uint32_t program[] = {0xf8400012u, 0x14000001}; /* LDR X18 */
    for (unsigned separated = 0; separated < 2; separated++) {
        mapping = separated ? 5 : 1;
        hv_knob[HV_K_CROSS_PAGE] = 2;
        run(program, 2, DATA_PA + 4093, -1, 1, 2, 0, 0, &warm);
        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
        uint64_t successes = cpu.pc_state->perf.cross_refill_successes;
        uint64_t walks = cpu.pc_state->perf.cross_refill_walks, begin = hv_host_counter();
        for (unsigned i = 0; i < 1000; i++) {
            hv_tlb_flush_va(&cpu, DATA_PA);
            hv_tlb_flush_va(&cpu, DATA_PA + 4096);
            cpu.pc = CODE_PA;
            assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[18] == warm.x[18]);
        }
        assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
        assert(cpu.pc_state->perf.cross_refill_successes == successes + 1000);
        assert(cpu.pc_state->perf.cross_refill_walks == walks + 2000);
        printf("PASS: 1000 repeated two-page invalidations separated=%u helpers=0 walks=2000 ms=%.3f\n",
            separated, (hv_host_counter() - begin) / 24000.0);
    }
    mapping = 0;
}

static void mapped_refill_simd_tests(void) {
    enum { COUNT = 193, BYTES = 4096 };
    static _Alignas(16384) uint8_t windows[COUNT][BYTES];
    static Result baseline, optimized;
    const uint64_t base = 0xfc00000000ull;
    const uint32_t program[] = {
        0x3dc00000, /* ldr q0, [x0] */
        0xad407c1e, /* ldp q30, q31, [x0] */
        0x3d80080f, /* str q15, [x0, #32] */
        0x14000001
    };
    mapping = 0;
    for (unsigned i = 0; i < COUNT; i++)
        assert(!hv_machine_map_window(&machine, base + (uint64_t)i * BYTES * 2, windows[i], BYTES));
    for (int layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned i = 0; i < COUNT; i++) {
            for (unsigned j = 0; j < 48; j++) windows[i][j] = (i * 17 + j * 73) & 255;
            run(program, 4, base + (uint64_t)i * BYTES * 2, -1, 1, 0, 0, 0, &baseline);
            uint8_t expected[48];
            memcpy(expected, windows[i], sizeof expected);
            for (unsigned j = 0; j < 48; j++) windows[i][j] = (i * 17 + j * 73) & 255;
            uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
            run(program, 4, base + (uint64_t)i * BYTES * 2, 0, 1, 0, 0, 0, &optimized);
            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
            assert(optimized.reason == HV_EXIT_HALT);
            assert(!memcmp(&baseline, &optimized, sizeof baseline));
            assert(!memcmp(expected, windows[i], sizeof expected));
            assert(!memcmp(&optimized.v[0], windows[i], 16));
            assert(!memcmp(&optimized.v[30], windows[i], 32));
        }
    }
    for (unsigned i = 0; i < COUNT; i++) {
        uint64_t address = base + (uint64_t)i * BYTES * 2;
        hv_machine_unmap_window(&machine, address);
        HvWindow result;
        assert(!hv_window_lookup(&machine, address, &result));
    }
    assert(!machine.nwindows);
    hv_tlb_tmajor = 0;
    puts("PASS: 386 cold mapped-window JIT runs preserve all SIMD/FP state, with no complete helpers");
}

static void single_refill_invalidation_tests(void) {
    static Result expected;
    const struct { uint32_t insn; unsigned bytes; } operations[] = {
        {0xf8400012, 8},  /* ldr x18, [x0] */
        {0x38400012, 1},  /* ldrb w18, [x0] */
        {0x3dc0001f, 16}, /* ldr q31, [x0] */
        {0xad407c1e, 32}, /* ldp q30, q31, [x0] */
        {0x085f7c12, 1},  /* ldxrb w18, [x0] */
        {0xf8000012, 8},  /* str x18, [x0] */
        {0x3d80001f, 16}, /* str q31, [x0] */
        {0xad007c1e, 32}, /* stp q30, q31, [x0] */
    };
    unsigned cases = 0, mismatches = 0;
    int recheck = hv_knob[HV_K_RECHECK];
    for (int layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (int flat = 0; flat < 2; flat++) {
            hv_knob[HV_K_TEST2] = flat;
            for (int exact = 0; exact < 2; exact++) {
                hv_knob[HV_K_RECHECK] = exact;
                for (unsigned op = 0; op < sizeof operations / sizeof *operations; op++) {
                    for (unsigned tail = 0; tail < 2; tail++) {
                        uint32_t program[] = {operations[op].insn, 0x14000001};
                        uint64_t address = DATA_PA + (tail ? 4096 - operations[op].bytes : 64);
                        mapping = 1;
                        run(program, 2, address, 0, 1, 1, 0, 0, &expected);
                        assert(expected.reason == HV_EXIT_HALT && expected.pc == CODE_PA + sizeof program);
                        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                        uint64_t retries = cpu.pc_state->perf.refill_failed[HV_REFILL_RETRY];
                        for (unsigned i = 0; i < 100; i++) {
                            if (i % 3 == 0) hv_tlb_flush_va(&cpu, DATA_PA);
                            else if (i % 3 == 1) hv_tlb_flush_user(&cpu);
                            else hv_tlb_flush(&cpu);
                            cpu.pc = CODE_PA;
                            assert(hv_run(&cpu) == HV_EXIT_HALT);
                            assert(!memcmp(expected.x, cpu.x, sizeof cpu.x));
                            assert(!memcmp(expected.v, cpu.v, sizeof cpu.v));
                            assert(expected.nzcv == cpu.nzcv && expected.fpcr == cpu.fpcr &&
                                expected.fpsr == cpu.fpsr && expected.sp == cpu.sp);
                            assert(!memcmp(expected.bytes, data, sizeof data));
                        }
                        helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM] - helpers;
                        retries = cpu.pc_state->perf.refill_failed[HV_REFILL_RETRY] - retries;
                        unsigned coarse_tail = tail && operations[op].bytes < HV_TLB_ADJ + 1 && !exact;
                        unsigned wanted = coarse_tail ? 100 : 0;
                        if (helpers != wanted) {
                            printf("FAIL: repeated single refill layout=%d flat=%d exact=%d op=%u tail=%u helpers=%llu expected=%u retries=%llu\n",
                                layout, flat, exact, op, tail, (unsigned long long)helpers,
                                wanted, (unsigned long long)retries);
                            mismatches++;
                        }
                        cases++;
                    }
                }
            }
        }
    }
    hv_knob[HV_K_RECHECK] = recheck;
    hv_knob[HV_K_TEST2] = 0;
    hv_tlb_tmajor = 0;
    mapping = 0;
    printf("%s: %u repeated single-page refill cases; coarse-tail retry guard remains bounded\n",
        mismatches ? "FAIL" : "PASS", cases);
    assert(!mismatches);
}

static uint32_t writeback_op(unsigned kind, unsigned load, unsigned rn,
    unsigned rt, unsigned rt2, int immediate, int pre) {
    unsigned mode = pre ? 3 : 1;
    if (kind < 2) {
        uint32_t bits = kind ? 0x3c800000u : 0xf8000000u;
        return bits | load << 22 | ((unsigned)immediate & 511) << 12 |
            mode << 10 | rn << 5 | rt;
    }
    unsigned size = kind == 3 ? 4 : 3;
    return 0xa8000000u | (kind == 3 ? 1u << 26 : 0) | load << 22 |
        mode << 23 | (((unsigned)(immediate >> size)) & 127) << 15 | rt2 << 10 | rn << 5 | rt;
}

static void writeback_refill_tests(void) {
    static Result baseline[2][2][2], optimized;
    const unsigned registers[] = {0, 6, 7, 15, 18, 28, 30, 31};
    unsigned checks = 0;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned separated = 0; separated < 2; separated++) {
            mapping = separated ? 5 : 1;
            for (unsigned kind = 0; kind < 4; kind++)
                for (unsigned load = 0; load < 2; load++)
                    for (unsigned reg = 0; reg < 8; reg++)
                        for (unsigned pre = 0; pre < 2; pre++)
                            for (unsigned negative = 0; negative < 2; negative++) {
                                unsigned rn = registers[reg], rt = kind & 1 ? 31 : registers[(reg + 1) % 8];
                                unsigned rt2 = kind & 1 ? 30 : registers[(reg + 3) % 8];
                                unsigned bytes = kind == 0 ? 8 : kind == 3 ? 32 : 16;
                                int immediate = negative ? -32 : 32;
                                uint32_t program[3];
                                unsigned count = 0;
                                if (rn != 0 && rn != 31) program[count++] = 0xaa0003e0u | rn; /* mov rn, x0 */
                                program[count++] = writeback_op(kind, load, rn, rt, rt2, immediate, pre);
                                program[count++] = 0x14000001;
                                for (unsigned fast = 0; fast < 2; fast++) {
                                    machine.slow_mem = !fast;
                                    hv_knob[HV_K_CROSS_PAGE] = 2;
                                    hv_flush_blocks(&machine);
                                    reuse_blocks = 1;
                                    for (unsigned edge = 0; edge < 2; edge++)
                                        for (unsigned level = 0; level < 2; level++)
                                            for (unsigned warm = 0; warm < 2; warm++) {
                                                uint64_t address = DATA_PA + (edge ? 4096 - bytes / 2 : 128);
                                                uint64_t base = address - (pre ? immediate : 0);
                                                uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                                                run(program, count, base, -1, level, warm ? 2 : 0, 0, 0,
                                                    fast ? &optimized : &baseline[edge][level][warm]);
                                                if (!fast) continue;
                                                if (memcmp(&baseline[edge][level][warm], &optimized, sizeof optimized)) {
                                                    fprintf(stderr, "FAIL writeback state layout=%u split=%u kind=%u load=%u rn=%u pre=%u negative=%u edge=%u EL%u warm=%u\n",
                                                        layout, separated, kind, load, rn, pre, negative, edge, level, warm);
                                                    abort();
                                                }
                                                assert(optimized.reason == HV_EXIT_HALT && optimized.pc == CODE_PA + count * 4);
                                                assert((rn == 31 ? optimized.sp : optimized.x[rn]) == base + immediate);
                                                if (cpu.pc_state->perf.helper_calls[HV_OP_MEM] != helpers) {
                                                    fprintf(stderr, "FAIL writeback helper layout=%u split=%u kind=%u load=%u rn=%u pre=%u negative=%u edge=%u EL%u warm=%u\n",
                                                        layout, separated, kind, load, rn, pre, negative, edge, level, warm);
                                                    abort();
                                                }
                                                checks++;
                                            }
                                    reuse_blocks = 0;
                                }
                            }
        }
    }
    machine.slow_mem = mapping = reuse_blocks = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u helper-free cold/warm pre/post writeback scalar/SIMD/pair/SP checks\n", checks);
}

static void writeback_fallback_compare(const uint32_t *program, unsigned count,
    uint64_t base, int level, int warm, int readonly, int code_data) {
    static Result baseline, optimized;
    machine.slow_mem = 1;
    run(program, count, base, -1, level, warm, readonly, code_data, &baseline);
    machine.slow_mem = 0;
    uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
    run(program, count, base, -1, level, warm, readonly, code_data, &optimized);
    assert(!memcmp(&baseline, &optimized, sizeof optimized));
    assert(optimized.reason == HV_EXIT_HALT);
    assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers + 1);
}

static void writeback_fallback_tests(void) {
    unsigned faults = 0, io = 0, aliases = 0;
    hv_knob[HV_K_CROSS_PAGE] = 2;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned kind = 0; kind < 4; kind++)
            for (unsigned load = 0; load < 2; load++)
                for (unsigned pre = 0; pre < 2; pre++)
                    for (unsigned negative = 0; negative < 2; negative++)
                        for (unsigned stack = 0; stack < 2; stack++) {
                            unsigned rn = stack ? 31 : 18;
                            int immediate = negative ? -32 : 32;
                            unsigned bytes = kind == 0 ? 8 : kind == 3 ? 32 : 16;
                            uint32_t program[3];
                            unsigned count = 0;
                            if (!stack) program[count++] = 0xaa0003f2; /* mov x18, x0 */
                            program[count++] = writeback_op(kind, load, rn, 6, 28, immediate, pre);
                            program[count++] = 0x14000001;
                            uint64_t address = DATA_PA + 4096 - bytes / 2;
                            uint64_t base = address - (pre ? immediate : 0);
                            for (int level = 0; level < 2; level++)
                                for (unsigned warm = 0; warm < 2; warm++)
                                    for (unsigned page = 0; page < 2; page++) {
                                        mapping = load ? (page ? 3 : 6) : (page ? 2 : 4);
                                        writeback_fallback_compare(program, count, base, level, warm ? 3 : 0, 0, 0);
                                        faults++;
                                    }
                            mapping = 0;
                            base = DEVICE_PA + 128 - (pre ? immediate : 0);
                            writeback_fallback_compare(program, count, base, 1, 0, 0, 0);
                            io++;
                            if (!load) {
                                mapping = 1;
                                base = DATA_PA + 128 - (pre ? immediate : 0);
                                writeback_fallback_compare(program, count, base, 1, 0, 1, 0);
                                writeback_fallback_compare(program, count, base, 1, 0, 0, 1);
                                faults += 2;
                            }
                        }
        mapping = 5;
        for (unsigned pair = 0; pair < 2; pair++)
            for (unsigned pre = 0; pre < 2; pre++)
                for (unsigned stolen = 0; stolen < 2; stolen++)
                    for (unsigned second = 0; second <= pair; second++)
                        for (unsigned edge = 0; edge < 2; edge++)
                            for (unsigned warm = 0; warm < 2; warm++) {
                                unsigned rn = stolen ? 18 : 0;
                                uint32_t program[3];
                                unsigned count = 0;
                                if (stolen) program[count++] = 0xaa0003f2;
                                program[count++] = writeback_op(pair ? 2 : 0, 1, rn,
                                    second ? 6 : rn, second ? rn : 28, 32, pre);
                                program[count++] = 0x14000001;
                                uint64_t base = DATA_PA + (edge ? 4093 : 128) - (pre ? 32 : 0);
                                writeback_fallback_compare(program, count, base, 1, warm ? 2 : 0, 0, 0);
                                aliases++;
                            }
    }
    machine.slow_mem = mapping = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: writeback fallbacks preserve exact faults/partial stores (%u), MMIO order (%u), and load/base aliases (%u)\n",
        faults, io, aliases);
}

static void writeback_revocation_tests(void) {
    static Result baseline, optimized;
    unsigned checks = 0;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned kind = 0; kind < 4; kind++)
            for (unsigned load = 0; load < 2; load++)
                for (unsigned pre = 0; pre < 2; pre++)
                    for (unsigned page = 0; page < 2; page++) {
                        unsigned bytes = kind == 0 ? 8 : kind == 3 ? 32 : 16;
                        uint32_t program[] = {writeback_op(kind, load, 31, 6, 28, -32, pre), 0x14000001};
                        uint64_t base = DATA_PA + 4096 - bytes / 2 + (pre ? 32 : 0);
                        int denied = load ? (page ? 3 : 6) : (page ? 2 : 4);
                        machine.slow_mem = 1;
                        mapping = denied;
                        run(program, 2, base, -1, 1, 3, 0, 0, &baseline);
                        machine.slow_mem = 0;
                        mapping = 5;
                        run(program, 2, base, -1, 1, 2, 0, 0, &optimized);
                        assert(optimized.pc == CODE_PA + sizeof program);
                        uint64_t translations = machine.stats.translations;
                        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                        mapping = denied;
                        reuse_blocks = 1;
                        run(program, 2, base, -1, 1, 3, 0, 0, &optimized);
                        reuse_blocks = 0;
                        assert(machine.stats.translations == translations);
                        assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers + 1);
                        assert(!memcmp(&baseline, &optimized, sizeof optimized));
                        checks++;
                    }
    }
    machine.slow_mem = mapping = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u cached writeback translations observe page revocation with exact base/fault/partial-store state\n", checks);
}

static unsigned vector_forms(uint32_t *forms) {
    unsigned count = 0;
    const unsigned opcodes[] = {0, 2, 4, 6, 7, 8, 10};
    for (unsigned q = 0; q < 2; q++)
        for (unsigned load = 0; load < 2; load++)
            for (unsigned i = 0; i < sizeof opcodes / sizeof *opcodes; i++)
                for (unsigned size = 0; size < 4; size++) {
                    uint32_t insn = 0x0c00001fu | q << 30 | load << 22 | opcodes[i] << 12 | size << 10;
                    HvMemOp op;
                    if (!hv_mem_decode(insn, &op)) forms[count++] = insn;
                }
    for (unsigned elements = 1; elements <= 4; elements++)
        for (unsigned size = 0; size < 4; size++)
            for (unsigned load = 0; load < 2; load++)
                for (unsigned q = 0; q < 2; q++) {
                    unsigned opcode = (size == 0 ? 0 : size == 1 ? 2 : 4) | (elements > 2);
                    unsigned size_bits = size == 0 ? 3 : size == 1 ? 2 : size == 2 ? 0 : 1;
                    unsigned s = size < 3; /* upper valid lane within each Q half */
                    uint32_t insn = 0x0d00001fu | q << 30 | load << 22 | ((elements - 1) & 1) << 21 |
                        opcode << 13 | s << 12 | size_bits << 10;
                    HvMemOp op;
                    assert(!hv_mem_decode(insn, &op));
                    forms[count++] = insn;
                    if (load) {
                        insn = 0x0d40001fu | q << 30 | ((elements - 1) & 1) << 21 |
                            (6u | (elements > 2)) << 13 | size << 10;
                        assert(!hv_mem_decode(insn, &op) && op.index == 255);
                        forms[count++] = insn;
                    }
                }
    assert(count <= 256);
    return count;
}

static void vector_refill_tests(void) {
    uint32_t forms[256];
    unsigned form_count = vector_forms(forms), checks = 0;
    static Result baseline[2][2], optimized;
    const unsigned bases[] = {0, 6, 7, 15, 18, 28, 31};
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned f = 0; f < form_count; f++)
            for (unsigned b = 0; b < sizeof bases / sizeof *bases; b++)
                for (unsigned mode = 0; mode < 3; mode++) {
                    unsigned rn = bases[b];
                    unsigned rm = mode == 2 ? bases[(b + f) % 6] : 31;
                    uint32_t insn = forms[f] | rn << 5 | (mode ? 1u << 23 | rm << 16 : 0);
                    HvMemOp op;
                    assert(!hv_mem_decode(insn, &op) && op.bytes <= 64);
                    uint32_t program[3];
                    unsigned count = 0;
                    if (rn != 0 && rn != 31) program[count++] = 0xaa0003e0u | rn;
                    program[count++] = insn;
                    program[count++] = 0x14000001;
                    mapping = 1;
                    for (unsigned fast = 0; fast < 2; fast++) {
                        machine.slow_mem = !fast;
                        hv_flush_blocks(&machine);
                        reuse_blocks = 1;
                        for (unsigned level = 0; level < 2; level++)
                            for (unsigned tail = 0; tail < 2; tail++) {
                                uint64_t address = DATA_PA + (tail ? 4096 - op.bytes : 128);
                                uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                                run(program, count, address, -1, level, 0, 0, 0,
                                    fast ? &optimized : &baseline[level][tail]);
                                if (!fast) continue;
                                if (memcmp(&baseline[level][tail], &optimized, sizeof optimized)) {
                                    fprintf(stderr, "FAIL vector refill state insn=%08x bytes=%u layout=%u EL%u tail=%u\n",
                                        insn, op.bytes, layout, level, tail);
                                    assert(0);
                                }
                                assert(optimized.pc == CODE_PA + count * 4 && optimized.reason == HV_EXIT_HALT);
                                if (cpu.pc_state->perf.helper_calls[HV_OP_MEM] != helpers) {
                                    fprintf(stderr, "FAIL vector refill helper insn=%08x bytes=%u layout=%u EL%u tail=%u\n",
                                        insn, op.bytes, layout, level, tail);
                                    assert(0);
                                }
                                checks++;
                            }
                        reuse_blocks = 0;
                    }
                }
    }
    machine.slow_mem = mapping = reuse_blocks = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u SIMD structure/lane/replicate forms, %u helper-free cold single-page/base/postindex/SP checks\n",
        form_count, checks);
}

static void vector_fallback_tests(void) {
    uint32_t forms[256];
    unsigned form_count = vector_forms(forms), checks = 0;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned f = 0; f < form_count; f++)
            for (unsigned stack = 0; stack < 2; stack++) {
                unsigned rn = stack ? 31 : 18;
                /* POST register: update amount aliases the original integer base. */
                uint32_t insn = forms[f] | rn << 5 | 1u << 23 | (stack ? 28u : rn) << 16;
                HvMemOp op;
                assert(!hv_mem_decode(insn, &op));
                uint32_t program[3];
                unsigned count = 0;
                if (!stack) program[count++] = 0xaa0003f2;
                program[count++] = insn;
                program[count++] = 0x14000001;
                for (unsigned warm = 0; warm < 2; warm++) {
                    /* Same-page permission failures, with any permitted read tag warm. */
                    mapping = op.load ? 6 : 4;
                    writeback_fallback_compare(program, count, DATA_PA + 128, 1, warm ? 3 : 0, 0, 0);
                    checks++;
                    if (op.bytes > 1) {
                        uint64_t address = DATA_PA + 4096 - op.bytes / 2;
                        mapping = op.load ? 3 : 2;
                        writeback_fallback_compare(program, count, address, 1, warm ? 3 : 0, 0, 0);
                        checks++;
                    }
                }
                mapping = 0;
                writeback_fallback_compare(program, count, DEVICE_PA + 128, 1, 0, 0, 0);
                checks++;
                if (op.store) {
                    mapping = 1;
                    writeback_fallback_compare(program, count, DATA_PA + 128, 1, 0, 1, 0);
                    writeback_fallback_compare(program, count, DATA_PA + 128, 1, 0, 0, 1);
                    checks += 2;
                }
            }
    }
    machine.slow_mem = mapping = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u SIMD structure/lane/replicate permission/cross-page/MMIO/ROM/code fallback checks\n", checks);
}

static unsigned vector_cross_checks, vector_cross_helpers;

static void vector_cross_compare(uint32_t insn, uint64_t address, int level, int warm) {
    static Result baseline, native;
    HvMemOp op;
    assert(!hv_mem_decode(insn, &op));
    uint32_t program[3];
    unsigned count = 0;
    if (op.rn && op.rn != 31) program[count++] = 0xaa0003e0u | op.rn;
    program[count++] = insn;
    program[count++] = 0x14000001;
    machine.slow_mem = 1;
    run(program, count, address, -1, level, warm, 0, 0, &baseline);
    machine.slow_mem = 0;
    uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
    run(program, count, address, -1, level, warm, 0, 0, &native);
    if (memcmp(&baseline, &native, sizeof native)) {
        fprintf(stderr, "FAIL vector cross insn=%08x bytes=%u map=%d layout=%d EL%d warm=%d address=%llx\n",
            insn, op.bytes, mapping, hv_tlb_tmajor, level, warm, (unsigned long long)address);
        assert(0);
    }
    assert(native.reason == HV_EXIT_HALT && native.pc == CODE_PA + count * 4);
    uint64_t delta = cpu.pc_state->perf.helper_calls[HV_OP_MEM] - helpers;
#ifndef HV_VECTOR_CROSS_REFERENCE
    assert(delta == 0);
#endif
    vector_cross_helpers += delta;
    vector_cross_checks++;
}

static void vector_cross_tests(void) {
    uint32_t forms[256];
    unsigned count = vector_forms(forms);
    const unsigned bases[] = {0, 6, 7, 15, 18, 28, 31};
    hv_knob[HV_K_CROSS_PAGE] = 2;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned f = 0; f < count; f++) {
            HvMemOp op;
            assert(!hv_mem_decode(forms[f], &op));
            if (op.bytes < 2) continue;
            for (unsigned separated = 0; separated < 2; separated++) {
                mapping = separated ? 5 : 1;
                /* Every split position, including elements split at a byte boundary. */
                for (unsigned first = 1; first < op.bytes; first++) {
                    unsigned pick = f + first + layout + separated;
                    unsigned rn = bases[pick % 7], mode = pick % 3;
                    unsigned rm = (pick & 1) ? rn : bases[(pick + 3) % 6];
                    if (rm == 31) rm = 28;
                    uint32_t insn = forms[f] | rn << 5 |
                        (mode ? 1u << 23 | (mode == 1 ? 31 : rm) << 16 : 0);
                    vector_cross_compare(insn, DATA_PA + 4096 - first, pick & 1, pick % 4);
                }
                /* Cover every borrowed base and all three addressing forms. */
                for (unsigned b = 0; b < 7; b++)
                    for (unsigned mode = 0; mode < 3; mode++) {
                        unsigned rn = bases[b], rm = (b + f) & 1 ? rn : bases[(b + 2) % 6];
                        if (rm == 31) rm = 28;
                        uint32_t insn = forms[f] | rn << 5 |
                            (mode ? 1u << 23 | (mode == 1 ? 31 : rm) << 16 : 0);
                        vector_cross_compare(insn, DATA_PA + 4096 - op.bytes / 2,
                            (f + b + mode) & 1, (f + b + mode + layout) % 4);
                    }
            }
        }
    }
    machine.slow_mem = mapping = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u cross-page SIMD structure/lane/replicate split-boundary and operand checks, %u complete helpers\n",
        vector_cross_checks, vector_cross_helpers);
}

static void vector_cross_repeated_tests(void) {
    const uint32_t forms[] = {0x4c407c1f, 0x4c40001f, 0x0d40601f, 0x4d60ec1f};
    static Result expected;
    unsigned checks = 0;
    for (unsigned separated = 0; separated < 2; separated++)
        for (unsigned f = 0; f < sizeof forms / sizeof *forms; f++) {
            mapping = separated ? 5 : 1;
            HvMemOp op;
            assert(!hv_mem_decode(forms[f], &op) && op.bytes > 1 && op.load);
            uint32_t program[] = {forms[f], 0x14000001};
            run(program, 2, DATA_PA + 4096 - op.bytes / 2, -1, 1, 0, 0, 0, &expected);
            uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
            uint64_t refills = cpu.pc_state->perf.cross_refill_successes;
            uint64_t translations = machine.stats.translations;
            for (unsigned repeat = 0; repeat < 1000; repeat++) {
                hv_tlb_flush_va(&cpu, DATA_PA);
                hv_tlb_flush_va(&cpu, DATA_PA + 4096);
                cpu.pc = CODE_PA;
                assert(hv_run(&cpu) == HV_EXIT_HALT);
                assert(!memcmp(cpu.v, expected.v, sizeof cpu.v));
                assert(!memcmp(cpu.x, expected.x, sizeof cpu.x));
            }
#ifndef HV_VECTOR_CROSS_REFERENCE
            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
            assert(cpu.pc_state->perf.cross_refill_successes == refills + 1000);
#else
            (void)helpers; (void)refills;
#endif
            assert(machine.stats.translations == translations);
            checks += 1000;
        }
    mapping = 0;
    printf("PASS: %u two-page SIMD invalidations keep cached native translations and exact vector state\n", checks);
}

static void vector_cross_revocation_tests(void) {
    uint32_t forms[256];
    unsigned count = vector_forms(forms), checks = 0;
    static Result warm;
    static HvCpu saved;
    static uint8_t before[DATA_BYTES], expected[DATA_BYTES];
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned f = 0; f < count; f++) {
            uint32_t insn = forms[f] | 18u << 5 | 1u << 23 | 18u << 16;
            HvMemOp op;
            assert(!hv_mem_decode(insn, &op));
            if (op.bytes < 2) continue;
            for (unsigned page = 0; page < 2; page++) {
                uint32_t program[] = {0xaa0003f2, insn, 0x14000001};
                uint64_t address = DATA_PA + 4096 - op.bytes / 2;
                mapping = 5;
                run(program, 3, address, -1, 1, 3, 0, 0, &warm);
                cpu.pc = CODE_PA + 4;
                cpu.x[18] = address;
                for (unsigned v = 0; v < 32; v++) cpu.v[v] ^= ~(__uint128_t)0;
                tables[1536 + DATA_PA / 4096 + page] = 0;
                hv_tlb_flush_va(&cpu, DATA_PA + page * 4096);
                memcpy(&saved, &cpu, sizeof cpu);
                memcpy(before, data, sizeof before);
                assert(hv_mem_emulate(&cpu, insn, CODE_PA + 4) == 1);
                memcpy(expected, data, sizeof expected);
                uint64_t far = cpu.far_el1, esr = cpu.esr_el1, elr = cpu.elr_el1;
                __uint128_t vectors[32];
                uint64_t registers[31];
                memcpy(vectors, cpu.v, sizeof vectors);
                memcpy(registers, cpu.x, sizeof registers);
                memcpy(&cpu, &saved, sizeof cpu);
                memcpy(data, before, sizeof before);
                assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == 0x11200);
                assert(cpu.far_el1 == far && cpu.esr_el1 == esr && cpu.elr_el1 == elr);
                assert(!memcmp(data, expected, sizeof expected) &&
                    !memcmp(cpu.v, vectors, sizeof vectors) && !memcmp(cpu.x, registers, sizeof registers));
                checks++;
            }
        }
    }
    mapping = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u cached cross-page SIMD forms observe either-page revocation with exact faults, partial stores and writeback\n",
        checks);
}

static void vector_repeated_tests(void) {
    const uint32_t forms[] = {0x4c407c1f, 0x4c40001f, 0x0d40601f, 0x4d40c01f};
    static Result expected;
    unsigned checks = 0;
    for (unsigned i = 0; i < sizeof forms / sizeof *forms; i++) {
        uint32_t program[] = {forms[i], 0x14000001};
        HvMemOp op;
        assert(!hv_mem_decode(forms[i], &op) && op.load);
        mapping = 1;
        run(program, 2, DATA_PA + 128, -1, 1, 0, 0, 0, &expected);
        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
        uint64_t refills = cpu.pc_state->perf.refill_successes;
        uint64_t translations = machine.stats.translations;
        for (unsigned repeat = 0; repeat < 1000; repeat++) {
            hv_tlb_flush_va(&cpu, DATA_PA);
            cpu.pc = CODE_PA;
            assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == CODE_PA + sizeof program);
            assert(!memcmp(cpu.v, expected.v, sizeof cpu.v));
            assert(!memcmp(cpu.x, expected.x, sizeof cpu.x));
        }
        assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
        assert(cpu.pc_state->perf.refill_successes == refills + 1000);
        assert(machine.stats.translations == translations);
        checks += 1000;
    }
    mapping = 0;
    printf("PASS: %u repeated SIMD structure/lane/replicate invalidations refill without complete helpers\n", checks);
}

static void vector_revocation_tests(void) {
    uint32_t forms[256];
    unsigned form_count = vector_forms(forms), checks = 0;
    static Result baseline, native;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned f = 0; f < form_count; f++) {
            uint32_t insn = forms[f] | 18u << 5 | 1u << 23 | 18u << 16;
            uint32_t program[] = {0xaa0003f2, insn, 0x14000001};
            HvMemOp op;
            assert(!hv_mem_decode(insn, &op));
            int denied = op.load ? 6 : 4;
            machine.slow_mem = 1;
            mapping = denied;
            run(program, 3, DATA_PA + 128, -1, 1, 3, 0, 0, &baseline);
            machine.slow_mem = 0;
            mapping = 1;
            run(program, 3, DATA_PA + 128, -1, 1, 0, 0, 0, &native);
            assert(native.pc == CODE_PA + sizeof program);
            uint64_t translations = machine.stats.translations;
            uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
            mapping = denied;
            reuse_blocks = 1;
            run(program, 3, DATA_PA + 128, -1, 1, 3, 0, 0, &native);
            reuse_blocks = 0;
            assert(machine.stats.translations == translations);
            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers + 1);
            assert(!memcmp(&baseline, &native, sizeof native));
            checks++;
        }
    }
    machine.slow_mem = mapping = 0;
    hv_tlb_tmajor = 0;
    printf("PASS: %u cached SIMD structure/lane/replicate translations observe permission revocation without base/SIMD commit\n",
        checks);
}

static void cached_mapping_tests(void) {
    uint32_t program[9];
    static Result result;
    for (unsigned i = 0; i < 8; i++) program[i] = single(1, 3, i + 1, 0, (int)i * 8);
    program[8] = 0x14000001;
    uint64_t translations = 0;
    for (unsigned phase = 0; phase < 3; phase++) {
        mapping = phase == 0 ? 1 : phase == 1 ? 5 : 6;
        reuse_blocks = phase != 0;
        run(program, 9, DATA_PA + 64, 0, 1, 0, 0, 0, &result);
        printf("Mapping phase %u: reason=%d pc=%llx esr=%llx elr=%llx\n", phase, result.reason,
            (unsigned long long)result.pc, (unsigned long long)result.esr, (unsigned long long)result.elr);
        if (phase == 0) translations = machine.stats.translations;
        else assert(machine.stats.translations == translations);
        if (mapping == 6) {
            assert(result.pc == 0x11200 && result.elr == CODE_PA);
        } else {
            assert(result.pc == CODE_PA + sizeof program);
            unsigned offset = mapping == 5 ? 4096 : 0;
            for (unsigned i = 0; i < 8; i++) {
                uint64_t expected;
                memcpy(&expected, data + offset + 64 + i * 8, 8);
                assert(result.x[i + 1] == expected);
            }
        }
    }
    mapping = reuse_blocks = 0;
    puts("PASS: cached translations follow remapping and unmapping after TLB invalidation");
}

int main(int argc, char **argv) {
    char error[256];
    if (hv_android_cpu_check(error, sizeof error)) { puts(error); return 1; }
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 8u << 20));
    assert(!hv_machine_add_ram(&machine, CODE_PA, sizeof code_page, code_page, 0));
    assert(!hv_machine_add_ram(&machine, DATA_PA, sizeof data, data, 0));
    assert(!hv_machine_add_mmio(&machine, DEVICE_PA, DATA_BYTES, NULL, read_device, write_device, "memory test"));
    assert(!hv_machine_add_ram(&machine, PT_PA, sizeof tables, tables, 0));
    if (argc == 2 && !strcmp(argv[1], "--vector-fallbacks-only")) {
        vector_fallback_tests();
        vector_repeated_tests();
        vector_revocation_tests();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--vector-cross-compare")) {
        vector_cross_tests();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--vector-cross-only")) {
        vector_cross_tests();
        vector_cross_repeated_tests();
        vector_cross_revocation_tests();
        split_parallel_test(1);
        split_pressure_tests(1);
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--parallel-only")) {
        split_parallel_test(0);
        split_parallel_test(1);
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--vector-cross-tail-only")) {
        vector_cross_repeated_tests();
        vector_cross_revocation_tests();
        split_parallel_test(1);
        split_pressure_tests(1);
        vector_fallback_tests();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--vector-only")) {
        vector_refill_tests();
        vector_fallback_tests();
        vector_repeated_tests();
        vector_revocation_tests();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--writeback-only")) {
        writeback_refill_tests();
        writeback_fallback_tests();
        writeback_revocation_tests();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--single-refill-only")) {
        single_refill_invalidation_tests();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--split-only")) {
        split_operand_tests();
        split_parallel_test(0);
        split_pressure_tests(0);
        split_revocation_tests();
        split_aligned_store_test();
        cold_cross_tests();
        cold_cross_repeated_test();
        hv_machine_free(&machine);
        puts("PASS: split cross-page targeted tests");
        return 0;
    }
    correctness();
    mapped_refill_simd_tests();
    single_refill_invalidation_tests();
    writeback_refill_tests();
    writeback_fallback_tests();
    writeback_revocation_tests();
    vector_refill_tests();
    vector_fallback_tests();
    vector_repeated_tests();
    vector_revocation_tests();
    vector_cross_tests();
    vector_cross_repeated_tests();
    vector_cross_revocation_tests();
    split_parallel_test(1);
    split_pressure_tests(1);
    cached_mapping_tests();
    window_correctness();
    window_invalidation_tests();
    cross_page_tests();
    split_operand_tests();
    split_parallel_test(0);
    split_pressure_tests(0);
    split_revocation_tests();
    split_aligned_store_test();
    cold_cross_tests();
    cold_cross_repeated_test();
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        benchmark();
        hv_knob[HV_K_NATIVE_MAP] = 0;
        window_benchmark();
        mapped_range_benchmark();
    }
    if (argc == 2 && !strcmp(argv[1], "--mapped-bench")) mapped_range_benchmark();
    hv_machine_free(&machine);
    puts("PASS: adjacent memory-run tests");
    return 0;
}
