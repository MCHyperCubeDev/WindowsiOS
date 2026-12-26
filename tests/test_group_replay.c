#include "dispatch.h"
#include "mmu.h"
#include "translate.h"

#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CODE = 0x10000, DATA = 0x20000, PT = 0x80000000, DEVICE = 0x30000000 };
#define LOAD(rt, rn, off) (0xf9400000u | ((off) / 8u) << 10 | (rn) << 5 | (rt))
#define STORE(rt, rn, off) (0xf9000000u | ((off) / 8u) << 10 | (rn) << 5 | (rt))
#define PAIR(rt, rt2, rn, off) (0xa9400000u | ((off) / 8u) << 15 | (rt2) << 10 | (rn) << 5 | (rt))

static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint32_t code[4096];
static _Alignas(16384) uint8_t data[16384], tables[65536];
static unsigned table_used, checks, failures, alignment_check;

typedef struct { uint64_t offset, value; unsigned bytes, write; } Access;
static Access accesses[16];
static unsigned access_count;

static uint64_t device_read(void *opaque, uint64_t offset, unsigned bytes) {
    (void)opaque;
    uint64_t value = offset + bytes + 0x1234;
    assert(access_count < 16);
    accesses[access_count++] = (Access){offset, value, bytes, 0};
    return value;
}

static void device_write(void *opaque, uint64_t offset, uint64_t value, unsigned bytes) {
    (void)opaque;
    assert(access_count < 16);
    accesses[access_count++] = (Access){offset, value, bytes, 1};
}

static uint64_t table_alloc(void) {
    unsigned offset = table_used;
    table_used += 4096;
    assert(table_used <= sizeof tables);
    memset(tables + offset, 0, 4096);
    return PT + offset;
}

static void map_page(uint64_t root, uint64_t address, unsigned ap) {
    uint64_t table = root;
    for (int level = 0; level < 3; level++) {
        uint64_t *entry = (uint64_t *)(tables + table - PT)
            + ((address >> (39 - 9 * level)) & 511);
        if (!(*entry & 1)) *entry = table_alloc() | 3;
        table = *entry & 0x0000fffffffff000ull;
    }
    uint64_t *leaf = (uint64_t *)(tables + table - PT) + ((address >> 12) & 511);
    *leaf = address | 3 | 1u << 10 | (uint64_t)ap << 6;
}

typedef struct {
    uint64_t x[31], sp, pc, nzcv, fpcr, fpsr, esr, far, elr, spsr;
    __uint128_t vectors[32];
    int reason;
    unsigned el, spsel, access_count;
    Access accesses[16];
    uint8_t data[sizeof data];
    uint64_t helpers;
} Result;

typedef struct {
    const char *name;
    uint32_t words[8];
    unsigned count;
    uint64_t base;
    unsigned mmu, smc, warm;
    uint64_t expected_helpers;
} Case;

static void run_case(const Case *test, int slow, Result *result) {
    hv_flush_blocks(&machine);
    machine.slow_mem = slow;
    machine.chain = 0;
    for (int index = 0; index < machine.nram; index++)
        memset(machine.ram[index].code_pages, 0, (size_t)1 << machine.ram[index].pages_log2);
    for (unsigned offset = 0; offset < sizeof data; offset += 8) {
        uint64_t value = 0xabcdef0123456789ull ^ offset;
        memcpy(data + offset, &value, sizeof value);
    }
    memcpy(code, test->words, test->count * sizeof *code);
    hv_cpu_reset(&cpu, &machine);
    cpu.el = cpu.spsel = 1;
    cpu.cpacr_el1 = 3u << 20;
    if (alignment_check) cpu.sctlr_el1 |= 2;
    cpu.nzcv = 0xa0000000;
    cpu.sp = cpu.sp_el1 = test->base;
    cpu.vbar_el1 = 0x50000;
    for (unsigned index = 0; index < 31; index++)
        cpu.x[index] = 0x1020304050607080ull + index;
    for (unsigned index = 0; index < 32; index++)
        cpu.v[index] = ((__uint128_t)(0x12340000 + index) << 64) | (0xaabbcc00 + index);
    cpu.x[1] = test->base;
    if (test->mmu) {
        table_used = 0;
        cpu.ttbr0_el1 = table_alloc();
        map_page(cpu.ttbr0_el1, CODE, 0);
        for (unsigned page = 0; page < sizeof data; page += 4096)
            map_page(cpu.ttbr0_el1, DATA + page, page == 4096 ? 2 : 0);
        cpu.mair_el1 = 0xff;
        cpu.tcr_el1 = 16 | 1u << 23 | 5ull << 32;
        cpu.sctlr_el1 |= 1;
    }
    machine.stop_pc2 = cpu.vbar_el1 + 0x200;
    if (test->smc) {
        const uint32_t old_code[] = {0xd2800029, 0xd503201f}; /* mov x9, #1; nop */
        memcpy(data + 0x208, old_code, sizeof old_code);
        cpu.pc = DATA + 0x208;
        machine.stop_pc = DATA + 0x210;
        assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[9] == 1);
        cpu.x[9] = 0x1020304050607089ull;
        cpu.x[4] = 0xd503201fd2800549ull; /* mov x9, #42; nop */
    }
    if (test->warm) {
        uint64_t physical;
        assert(!hv_mmu_access(&cpu, test->base, HV_ACC_READ, 1, &physical));
        assert(!hv_mmu_access(&cpu, test->base + 32, HV_ACC_READ, 1, &physical));
    }
    cpu.pc = CODE;
    machine.stop_pc = CODE + test->count * 4;
    /* The retry guard belongs to HvPerCpu and survives architectural CPU reset. */
    cpu.pc_state->last_refill_key = 0;
    access_count = 0;
    memset(accesses, 0, sizeof accesses);
    uint64_t helpers = cpu.pc_state->perf.helper_calls[1];
    memset(result, 0, sizeof *result);
    result->reason = hv_run(&cpu);
    result->helpers = cpu.pc_state->perf.helper_calls[1] - helpers;
    memcpy(result->x, cpu.x, sizeof result->x);
    memcpy(result->vectors, cpu.v, sizeof result->vectors);
    result->sp = cpu.sp;
    result->pc = cpu.pc;
    result->nzcv = cpu.nzcv;
    result->fpcr = cpu.fpcr;
    result->fpsr = cpu.fpsr;
    result->esr = cpu.esr_el1;
    result->far = cpu.far_el1;
    result->elr = cpu.elr_el1;
    result->spsr = cpu.spsr_el1;
    result->el = cpu.el;
    result->spsel = cpu.spsel;
    result->access_count = access_count;
    memcpy(result->accesses, accesses, sizeof accesses);
    memcpy(result->data, data, sizeof data);
    if (test->smc) {
        cpu.pc = DATA + 0x208;
        machine.stop_pc = DATA + 0x210;
        assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[9] == 42);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 32u << 20));
    assert(!hv_machine_add_ram(&machine, CODE, sizeof code, code, 1));
    assert(!hv_machine_add_ram(&machine, DATA, sizeof data, data, 0));
    assert(!hv_machine_add_ram(&machine, PT, sizeof tables, tables, 0));
    assert(!hv_machine_add_mmio(&machine, DEVICE, 4096, NULL, device_read, device_write, "replay"));
    assert(!hv_machine_add_ram(&machine, DEVICE + 4096, 4096, data, 0));
    const Case cases[] = {
        {"cold RAM", {LOAD(2,1,0), LOAD(3,1,8), STORE(4,1,16), PAIR(5,8,1,24)},
            4, DATA + 128, 0, 0, 0, 0},
        {"stolen registers", {LOAD(6,1,0), LOAD(18,1,8), STORE(28,1,16), PAIR(0,30,1,24)},
            4, DATA + 128, 0, 0, 0, 0},
        {"SP", {LOAD(2,31,0), LOAD(3,31,8), STORE(4,31,16)},
            3, DATA + 128, 0, 0, 0, 0},
        {"vectors", {0x3dc00022, 0x3d800423, 0x3dc00824},
            3, DATA + 128, 0, 0, 0, 0},
        {"page-end recheck", {LOAD(2,1,0), LOAD(3,1,8), STORE(4,1,16)},
            3, DATA + 4096 - 8, 0, 0, 0, 0},
        {"warm page-end recheck", {LOAD(2,1,0), LOAD(3,1,8), STORE(4,1,16)},
            3, DATA + 4096 - 8, 0, 0, 1, 0},
        {"cross-page access", {LOAD(2,1,0), LOAD(3,1,8), STORE(4,1,16)},
            3, DATA + 4096 - 4, 0, 0, 0, 0},
        {"MMIO order", {LOAD(2,1,0), STORE(4,1,8), LOAD(3,1,16)},
            3, DEVICE + 64, 0, 0, 0, 3},
        {"MMIO then RAM", {LOAD(2,1,0), STORE(4,1,8), LOAD(3,1,16)},
            3, DEVICE + 4096 - 8, 0, 0, 0, 1},
        {"precise permission fault", {STORE(4,1,0), STORE(5,1,8), STORE(8,1,16)},
            3, DATA + 4096 - 8, 1, 0, 0, 1},
        {"warm permission fault", {STORE(4,1,0), STORE(5,1,8), STORE(8,1,16)},
            3, DATA + 4096 - 8, 1, 0, 1, 1},
        {"code-page write", {LOAD(2,1,0), STORE(4,1,8), LOAD(3,1,16)},
            3, DATA + 0x200, 0, 1, 0, 1},
        {"interleaved ALU", {LOAD(2,1,0), 0x91000442, LOAD(3,1,8), STORE(2,1,16)},
            4, DATA + 128, 0, 0, 0, 0},
    };
    static Result baseline, fast;
    for (int groups = -1; groups <= 1; groups++) {
    hv_knob[HV_K_GROUPS] = groups;
    for (alignment_check = 0; alignment_check < 2; alignment_check++) {
    for (int layout = 0; layout < 2; layout++) {
        hv_knob[HV_K_TEST2] = layout;
        for (int mapped = 0; mapped < 2; mapped++) {
            hv_knob[HV_K_NATIVE_MAP] = mapped;
            for (unsigned index = 0; index < sizeof cases / sizeof *cases; index++) {
                const Case *test = &cases[index];
                run_case(test, 1, &baseline);
                run_case(test, 0, &fast);
                int same = !memcmp(&baseline, &fast, offsetof(Result, helpers));
                uint64_t expected = alignment_check && !strcmp(test->name, "cross-page access") ?
                    1 : test->expected_helpers;
                int helper_ok = fast.helpers == expected;
                if (alignment_check && !strcmp(test->name, "cross-page access")) {
                    assert(fast.elr == CODE && fast.far == test->base);
                    assert(fast.esr == (0x25ull << 26 | 1u << 25 | HV_FSC_ALIGNMENT));
                }
                checks++;
                if (!same || !helper_ok) failures++;
                printf("%s: %s groups=%d A=%u layout=%d mapped=%d state=%s helpers=%llu/%llu (expected %llu)\n",
                    same && helper_ok ? "PASS" : "FAIL", test->name, groups, alignment_check, layout, mapped,
                    same ? "same" : "DIFFERENT",
                    (unsigned long long)fast.helpers, (unsigned long long)baseline.helpers,
                    (unsigned long long)expected);
            }
        }
    }
    }
    }
    printf("%u grouped-replay differential checks, %u failures\n", checks, failures);
    hv_machine_free(&machine);
    return failures != 0;
}
