#include "dispatch.h"
#include "exception.h"
#include "memop.h"
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"

#include <assert.h>
#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

enum { CODE = 0x10000, DATA = 0x20000, DEVICE = 0x30000, PT = 0x80000000 };
#define SR(a,b,c,d,e) ((a)<<14 | (b)<<11 | (c)<<7 | (d)<<3 | (e))
extern uint32_t hv_helper(HvCpu *, const HvHelperInfo *);

static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint32_t code[4096];
static _Alignas(16384) uint8_t data[8192], tables[65536];
static unsigned checks, failures, state_failures, table_used, io_reads, io_writes;
static uint64_t io_data[2];
static uint64_t casp_normal_helpers, sysreg_el1_helpers;
#ifdef HV_FASTPATH_BASELINE
/* The pre-change engine has no session-reset export; keep the same test binary
   source buildable so its missing telemetry is reported as a failed check. */
void hv_sysreg_hot_reset(void) {}
#endif

static void check(int ok, const char *what, unsigned detail) {
    checks++;
    if (!ok) {
        if (strstr(what, "architectural state") || strstr(what, "system register state") ||
            strstr(what, "precise fault") || strstr(what, "preserve SIMD") ||
            strstr(what, "atomic increment") || strstr(what, "preserves borrowed"))
            state_failures++;
        if (failures < 24) printf("FAIL %s (%u)\n", what, detail);
        failures++;
    }
}

static uint64_t device_read(void *opaque, uint64_t offset, unsigned bytes) {
    (void)opaque;
    io_reads++;
    uint64_t v = 0;
    memcpy(&v, (uint8_t *)io_data + offset, bytes);
    return v;
}

static void device_write(void *opaque, uint64_t offset, uint64_t value, unsigned bytes) {
    (void)opaque;
    io_writes++;
    memcpy((uint8_t *)io_data + offset, &value, bytes);
}

static void reset(unsigned el) {
    hv_cpu_reset(&cpu, &machine);
    cpu.el = el;
    cpu.spsel = el;
    cpu.cpacr_el1 = 3u << 20;
    cpu.pc = CODE;
    cpu.sp = cpu.sp_el1 = DATA + 256;
    cpu.sp_el0 = DATA + 512;
    cpu.vbar_el1 = 0x50000;
    cpu.nzcv = 0xa0000000;
    for (unsigned i = 0; i < 31; i++) cpu.x[i] = 0x123456789abcdef0ull + i * 0x10101ull;
    for (unsigned i = 0; i < 32; i++) cpu.v[i] = ((__uint128_t)i << 80) | (0x87654321ull + i);
    cpu.pc_state->last_refill_key = 0;
    __atomic_store_n(&cpu.exit_req, 0, __ATOMIC_RELAXED);
    machine.chain = 0;
    machine.slow_mem = 0;
    machine.stop_pc = CODE + 4;
    machine.stop_pc2 = cpu.vbar_el1 + (el ? 0x200 : 0x400);
    io_reads = io_writes = 0;
}

typedef struct {
    uint64_t x[31], sp, pc, nzcv, esr, far, elr, spsr, fields[15];
    __uint128_t v[32];
    unsigned el, spsel, reads, writes;
    uint8_t memory[32];
} Result;

static void capture(Result *r, const void *memory) {
    memset(r, 0, sizeof *r);
    memcpy(r->x, cpu.x, sizeof r->x);
    memcpy(r->v, cpu.v, sizeof r->v);
    r->sp = cpu.sp; r->pc = cpu.pc; r->nzcv = cpu.nzcv;
    r->esr = cpu.esr_el1; r->far = cpu.far_el1;
    r->elr = cpu.elr_el1; r->spsr = cpu.spsr_el1;
    r->fields[0] = cpu.actlr_el1; r->fields[1] = cpu.afsr0_el1;
    r->fields[2] = cpu.afsr1_el1; r->fields[3] = cpu.par_el1;
    r->fields[4] = cpu.amair_el1; r->fields[5] = cpu.cntkctl_el1;
    r->fields[6] = cpu.el0_cnt;
    r->fields[7] = cpu.daif; r->fields[8] = cpu.pstate_extra;
    r->fields[9] = cpu.sp_el0; r->fields[10] = cpu.sp_el1;
    r->fields[11] = cpu.excl_addr; r->fields[12] = cpu.excl_size;
    r->fields[13] = cpu.fpcr; r->fields[14] = cpu.fpsr;
    r->el = cpu.el; r->spsel = cpu.spsel;
    r->reads = io_reads; r->writes = io_writes;
    memcpy(r->memory, memory, sizeof r->memory);
}

static uint64_t table_alloc(void) {
    unsigned offset = table_used;
    table_used += 4096;
    assert(table_used <= sizeof tables);
    memset(tables + offset, 0, 4096);
    return PT + offset;
}

static void map_page(uint64_t root, uint64_t va, uint64_t pa, unsigned ap) {
    uint64_t table = root;
    for (int level = 0; level < 3; level++) {
        uint64_t *entry = (uint64_t *)(tables + table - PT) + ((va >> (39 - 9 * level)) & 511);
        if (!(*entry & 1)) *entry = table_alloc() | 3;
        table = *entry & 0x0000fffffffff000ull;
    }
    uint64_t *leaf = (uint64_t *)(tables + table - PT) + ((va >> 12) & 511);
    *leaf = pa | 3 | 1u << 10 | (uint64_t)ap << 6;
}

/* scenario: ordinary, misaligned, MMIO, read-only, code page, unmapped, PAN. */
static void prepare_casp(unsigned rs, unsigned rn, unsigned size, int match, unsigned scenario) {
    reset(1);
    uint64_t address = scenario == 2 ? DEVICE : scenario == 5 ? 0x70000 : DATA + 128;
    if (scenario == 1) address++;
    if (rn == 31) cpu.sp = cpu.sp_el1 = address;
    else cpu.x[rn] = address;
    unsigned bytes = 4u << size;
    uint64_t first = cpu.x[rs], second = rs == 30 ? 0 : cpu.x[rs + 1];
    if (!match) first ^= 0x100;
    memset(data, 0, sizeof data);
    memset(io_data, 0, sizeof io_data);
    uint8_t *memory = scenario == 2 ? (uint8_t *)io_data : data + 128 + (scenario == 1);
    memcpy(memory, &first, bytes);
    memcpy(memory + bytes, &second, bytes);
    if (scenario == 3 || scenario == 6) {
        table_used = 0;
        cpu.ttbr0_el1 = table_alloc();
        map_page(cpu.ttbr0_el1, CODE, CODE, 0);
        map_page(cpu.ttbr0_el1, DATA, DATA, scenario == 3 ? 2 : 1);
        cpu.mair_el1 = 0xff;
        cpu.tcr_el1 = 16 | 1u << 23 | 5ull << 32;
        cpu.sctlr_el1 |= 1;
        if (scenario == 6) cpu.pstate_extra |= HV_PSTATE_PAN;
    }
    if (scenario == 4) {
        HvRam *ram = hv_ram_lookup(&machine, DATA);
        ram->code_pages[0] = 1;
    }
}

static void casp_case(unsigned rs, unsigned rt, unsigned rn, unsigned size, unsigned order,
                      int match, unsigned scenario) {
    hv_flush_blocks(&machine);
    memset(machine.ram[1].code_pages, 0, (size_t)1 << machine.ram[1].pages_log2);
    uint32_t insn = 0x08207c00u | size << 30 | (order & 1) << 22 | (order >> 1) << 15
        | rs << 16 | rn << 5 | rt;
    code[0] = insn;
    Result expected, actual;
    prepare_casp(rs, rn, size, match, scenario);
    int fault = hv_mem_emulate(&cpu, insn, CODE);
    if (!fault) cpu.pc = CODE + 4;
    capture(&expected, data + 120);
    uint64_t expected_io[2];
    memcpy(expected_io, io_data, sizeof expected_io);
    prepare_casp(rs, rn, size, match, scenario);
    uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
    int reason = hv_run(&cpu);
    capture(&actual, data + 120);
    unsigned detail = rs | rt << 5 | rn << 10 | size << 15 | scenario << 16 | order << 20;
    check(reason == HV_EXIT_HALT && !memcmp(&expected, &actual, sizeof actual)
        && !memcmp(expected_io, io_data, sizeof io_data), "CASP architectural state", detail);
    uint64_t delta = cpu.pc_state->perf.helper_calls[HV_OP_MEM] - helpers;
    if (!scenario) casp_normal_helpers += delta;
    check(delta == (scenario != 0),
        "CASP helper count", detail);
}

static void casp_tests(void) {
    static const unsigned bases[] = {1, 6, 7, 15, 18, 28, 30, 31};
    for (int layout = 0; layout < 2; layout++) {
        hv_knob[HV_K_TEST2] = layout;
        for (unsigned rs = 0; rs <= 30; rs += 2)
            for (unsigned rt = 0; rt <= 30; rt += 2)
                for (unsigned size = 0; size < 2; size++)
                    for (int match = 0; match < 2; match++)
                        casp_case(rs, rt, bases[(rs / 2 + rt / 2 + size) % 8], size,
                            (rs / 2 + rt / 2) % 4, match, 0);
        for (unsigned order = 0; order < 4; order++)
            for (unsigned size = 0; size < 2; size++)
                for (unsigned scenario = 1; scenario <= 6; scenario++)
                    casp_case(6, 28, 18, size, order, 1, scenario);
    }
    puts("CASP register, ordering, MMIO, alignment, permission and code-write cases complete");
}

static void sysreg_tests(void) {
    const unsigned registers[] = {
        SR(3,0,1,0,1), SR(3,0,5,1,0), SR(3,0,5,1,1), SR(3,0,7,4,0),
        SR(3,0,10,3,0), SR(3,0,5,2,0), SR(3,0,6,0,0), SR(3,0,14,1,0)
    };
    for (int layout = 0; layout < 2; layout++) {
        hv_knob[HV_K_TEST2] = layout;
        for (unsigned reg = 0; reg < sizeof registers / sizeof *registers; reg++)
            for (unsigned rt = 0; rt < 32; rt++)
                for (unsigned el = 0; el < 2; el++) {
                    hv_flush_blocks(&machine);
                    code[0] = 0xd5000000u | registers[reg] << 5 | rt; /* MSR */
                    code[1] = 0xd5200000u | registers[reg] << 5 | rt; /* MRS */
                    Result expected, actual;
                    reset(el);
                    int fault = hv_sysreg_msr(&cpu, code[0], CODE);
                    if (!fault) fault = hv_sysreg_mrs(&cpu, code[1], CODE + 4);
                    if (!fault) cpu.pc = CODE + 8;
                    capture(&expected, data);
                    reset(el);
                    machine.stop_pc = CODE + 8;
                    uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MRS]
                        + cpu.pc_state->perf.helper_calls[HV_OP_MSR];
                    int reason = hv_run(&cpu);
                    capture(&actual, data);
                    unsigned detail = reg | rt << 8 | el << 16 | layout << 17;
                    check(reason == HV_EXIT_HALT && !memcmp(&expected, &actual, sizeof actual),
                        "system register state / EL0 trap", detail);
                    uint64_t delta = cpu.pc_state->perf.helper_calls[HV_OP_MRS]
                        + cpu.pc_state->perf.helper_calls[HV_OP_MSR] - helpers;
                    if (el) sysreg_el1_helpers += delta;
                    check(delta == (el ? 0 : 1), "system register helper count", detail);
                }
    }
    for (unsigned reg = 0; reg < sizeof registers / sizeof *registers; reg++)
        for (unsigned rt = 0; rt < 32; rt++) {
            hv_flush_blocks(&machine);
            code[0] = 0xd5200000u | registers[reg] << 5 | rt;
            Result expected, actual;
            reset(0);
            assert(hv_sysreg_mrs(&cpu, code[0], CODE) == 1);
            capture(&expected, data);
            reset(0);
            check(hv_run(&cpu) == HV_EXIT_HALT, "EL0 MRS fault exit", reg | rt << 8);
            capture(&actual, data);
            check(!memcmp(&expected, &actual, sizeof actual), "EL0 MRS precise fault", reg | rt << 8);
        }
    puts("System register differential and privilege cases complete");
}

static void prepare_resume(void) {
    hv_flush_blocks(&machine);
    code[0] = 0xd503201f;
    reset(0);
    machine.chain = 1;
    assert(hv_run(&cpu) == HV_EXIT_HALT);
    machine.stop_pc = machine.stop_pc2 = 0;
    cpu.el = cpu.spsel = 1;
    cpu.spsr_el1 = 0;
    cpu.elr_el1 = CODE;
    cpu.pc = 0xffff800000010400ull;
    cpu.pc_state->irq_line = cpu.pc_state->fiq_line = 0;
    __atomic_store_n(&cpu.exit_req, 0, __ATOMIC_RELAXED);
}

static void clear_target(void) {
    uint64_t tag = CODE ^ cpu.ijc_salt[0];
    uint64_t *entry = cpu.pc_state->ijc + (size_t)hv_ijc_index(tag) * 2;
    memset(entry, 0, 32);
    cpu.pc_state->last_fill[0] = 0;
}

static void resume_tests(void) {
    HvHelperInfo eret = {.pc = 0xffff800000010400ull, .insn = 0xd69f03e0, .op = HV_OP_ERET};
    for (unsigned mode = 0; mode < 4; mode++) {
        prepare_resume();
        if (mode) clear_target();
        if (mode == 2) {
            memset(cpu.pc_state->ijc_keyed, 0, sizeof cpu.pc_state->ijc_keyed);
            cpu.pc_state->ijc_keyed_count = 1u << 17;
        }
        if (mode == 3) {
            memset(cpu.pc_state->ucode, 0, (1u << HV_UCODE_BITS) * sizeof *cpu.pc_state->ucode);
            cpu.pc_state->ucode_count = (1u << HV_UCODE_BITS) / 2;
        }
        uint64_t resumes = cpu.pc_state->perf.fast_resumes;
        uint64_t resolved = cpu.pc_state->perf.resume_resolved;
        check(!hv_helper(&cpu, &eret) && cpu.helper_ret && cpu.pc == CODE && !cpu.el
            && cpu.pc_state->perf.fast_resumes == resumes + 1, "ERET direct resume", mode);
        check(cpu.pc_state->perf.resume_resolved == resolved + (mode != 0),
            "ERET miss resolved with SIMD saved", mode);
        /* Do not retain an artificially saturated count into another case. */
        cpu.pc_state->ucode_count = cpu.pc_state->ijc_keyed_count = 0;
    }
    for (unsigned mode = 0; mode < 8; mode++) {
        unsigned reason = mode < 6 ? mode : 1;
        prepare_resume();
        if (reason == 0) machine.chain = 0;
        if (reason == 1) cpu.exit_req = 1;
        if (reason == 2) cpu.pc_state->irq_line = 1;
        if (reason == 3) cpu.timer_due = 1;
        if (reason == 4) cpu.elr_el1 = CODE + 128;
        if (reason == 5) cpu.elr_el1 = CODE + 2;
        if (mode == 6) { cpu.exit_req = 0; machine.flush_pending = 1; }
        if (mode == 7) { cpu.exit_req = 0; machine.stw_active = 1; }
        uint64_t refused = cpu.pc_state->perf.resume_fail[reason];
        check(hv_helper(&cpu, &eret) == 1 && !cpu.helper_ret
            && cpu.pc_state->perf.resume_fail[reason] == refused + 1, "ERET required exit", mode);
        cpu.pc_state->irq_line = 0;
        machine.flush_pending = machine.stw_active = 0;
    }
    puts("Resume cache capacity and mandatory-exit cases complete");
}

static void syscall_tests(void) {
    const uint64_t kernel = 0xffff800000010000ull;
    uint64_t saved_hz = hv_android_counter_hz;
    for (unsigned variant = 0; variant < 9; variant++) {
        unsigned mode = variant % 3;
        /* QEMU-user has a different counter rate. This enables the no-libc
           branch for semantics only; timers are disabled in this loop. */
        hv_android_counter_hz = variant < 3 ? 0 : variant < 6 ? 24000000 : 19200000;
        hv_flush_blocks(&machine);
        code[0] = 0xd4000001; /* svc #0 */
        code[1] = 0x91000529; /* add x9, x9, #1 */
        code[2] = 0xf100054a; /* subs x10, x10, #1 */
        code[3] = 0x54ffffa1; /* b.ne svc */
        code[(8192 + 0x400) / 4] = 0xd69f03e0; /* eret */
        reset(0);
        table_used = 0;
        cpu.ttbr0_el1 = table_alloc();
        cpu.ttbr1_el1 = table_alloc();
        map_page(cpu.ttbr0_el1, CODE, CODE, 1);
        map_page(cpu.ttbr1_el1, kernel, CODE + 8192, 0);
        cpu.mair_el1 = 0xff;
        cpu.tcr_el1 = 16 | 16ull << 16 | 2ull << 30 | 5ull << 32;
        cpu.sctlr_el1 |= 1;
        cpu.vbar_el1 = kernel;
        machine.chain = 1;
        machine.stop_pc = CODE + 16;
        machine.stop_pc2 = 0;
        cpu.pc = CODE + 4;
        cpu.x[10] = 1;
        assert(hv_run(&cpu) == HV_EXIT_HALT); /* compile the user continuation */
        cpu.el = cpu.spsel = 1;
        cpu.sp = cpu.sp_el1;
        cpu.pc = kernel + 0x400;
        cpu.pstate_extra |= HV_PSTATE_PAN;
        cpu.spsr_el1 = 0;
        cpu.elr_el1 = CODE + 4;
        cpu.x[10] = 1;
        assert(hv_run(&cpu) == HV_EXIT_HALT); /* compile the exception vector */
        cpu.pc = CODE;
        cpu.x[10] = 1;
        assert(hv_run(&cpu) == HV_EXIT_HALT); /* warm the actual exception-state variant */
        if (mode) {
            hv_ijc_reset(&cpu, 0);
            hv_ijc_reset(&cpu, 1);
            cpu.pc_state->last_fill[0] = cpu.pc_state->last_fill[1] = 0;
            if (mode == 1) {
                memset(cpu.pc_state->ijc_keyed, 0, sizeof cpu.pc_state->ijc_keyed);
                cpu.pc_state->ijc_keyed_count = 1u << 17;
            } else {
                memset(cpu.pc_state->ucode, 0, (1u << HV_UCODE_BITS) * sizeof *cpu.pc_state->ucode);
                cpu.pc_state->ucode_count = (1u << HV_UCODE_BITS) / 2;
            }
        }
        cpu.pc = CODE;
        cpu.x[9] = 0;
        cpu.x[10] = 1000;
        cpu.timer_due = 0;
        __atomic_store_n(&cpu.exit_req, 0, __ATOMIC_RELAXED);
        cpu.fpcr = (1u << 26) | (1u << 24);
        cpu.fpsr = 0x0800009f;
        __uint128_t vectors[32];
        memcpy(vectors, cpu.v, sizeof vectors);
        uint64_t resumes = cpu.pc_state->perf.fast_resumes;
        uint64_t light = cpu.pc_state->perf.light_resumes;
        uint64_t svcs = cpu.pc_state->perf.helper_calls[HV_OP_EXCEPTION];
        uint64_t erets = cpu.pc_state->perf.helper_calls[HV_OP_ERET];
        uint64_t refused[6];
        memcpy(refused, cpu.pc_state->perf.resume_fail, sizeof refused);
        check(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[9] == 1000 && !cpu.x[10]
            && !cpu.el && !memcmp(cpu.v, vectors, sizeof vectors),
            "1000 SVC/ERET round trips preserve SIMD", mode);
        if (cpu.pc_state->perf.fast_resumes - resumes != 2000) {
            printf("SVC mode %u: fast=%llu refusals", mode,
                (unsigned long long)(cpu.pc_state->perf.fast_resumes - resumes));
            for (unsigned i = 0; i < 6; i++)
                printf(" %llu", (unsigned long long)(cpu.pc_state->perf.resume_fail[i] - refused[i]));
            puts("");
        }
        check(cpu.pc_state->perf.fast_resumes - resumes == 2000,
            "SVC/ERET stay out of dispatcher", mode);
        uint64_t light_delta = cpu.pc_state->perf.light_resumes - light;
        check(variant >= 3 ? light_delta > 1900 : light_delta == 0,
            "hardware counter gates SIMD-live exception path", variant);
        check(cpu.pc_state->perf.helper_calls[HV_OP_EXCEPTION] - svcs == 1000 &&
            cpu.pc_state->perf.helper_calls[HV_OP_ERET] - erets == 1000,
            "exception counts include light and full paths exactly once", variant);
        check(cpu.fpcr == ((1u << 26) | (1u << 24)) && cpu.fpsr == 0x0800009f,
            "SVC/ERET preserve FP control and status", variant);
        printf("SVC variant %u: 2000 transitions, %llu without SIMD spills\n",
            variant, (unsigned long long)light_delta);
        if (!mode) {
            cpu.pc = CODE;
            cpu.x[9] = 0;
            cpu.x[10] = 100000;
            light = cpu.pc_state->perf.light_resumes;
            struct timespec begin, end;
            assert(!clock_gettime(CLOCK_MONOTONIC, &begin));
            int result = hv_run(&cpu);
            assert(!clock_gettime(CLOCK_MONOTONIC, &end));
            light_delta = cpu.pc_state->perf.light_resumes - light;
            check(result == HV_EXIT_HALT && cpu.x[9] == 100000 &&
                light_delta == (variant >= 3 ? 200000u : 0),
                "200000 cached exception transitions", variant);
            double ms = (end.tv_sec - begin.tv_sec) * 1000.0 + (end.tv_nsec - begin.tv_nsec) / 1000000.0;
            printf("BENCH exceptions hz=%llu transitions=200000 time_ms=%.3f light_resumes=%llu\n",
                (unsigned long long)hv_android_counter_hz, ms, (unsigned long long)light_delta);
        }
        /* Enter a compiled ERET directly so dispatch cannot reset the saturated
           filter first. Guest SIMD is live when the helper handles the reset. */
        HvBlock *vector = NULL;
        for (int i = 0; i < machine.nblocks; i++)
            if (machine.blocks[i].va == kernel + 0x400 &&
                machine.blocks[i].flags == (HV_BLOCK_EL1 | HV_BLOCK_SPX | HV_BLOCK_PAN))
                vector = &machine.blocks[i];
        assert(vector);
        cpu.el = cpu.spsel = 1;
        cpu.pstate_extra |= HV_PSTATE_PAN;
        cpu.pc = kernel + 0x400;
        cpu.sp = cpu.sp_el1;
        cpu.spsr_el1 = 0;
        cpu.elr_el1 = CODE + 4;
        cpu.x[9] = 0;
        cpu.x[10] = 1;
        hv_ijc_reset(&cpu, 0);
        memset(cpu.pc_state->ijc_keyed, 0, sizeof cpu.pc_state->ijc_keyed);
        cpu.pc_state->ijc_keyed_count = 1u << 17;
        cpu.pc_state->last_fill[0] = 0;
        cpu.exit_req = 0;
        hv_fp_enter(&cpu);
        hv_enter(&cpu, vector->code);
        hv_fp_leave(&cpu);
        check(cpu.pc == CODE + 16 && cpu.x[9] == 1 && !cpu.el &&
            !memcmp(cpu.v, vectors, sizeof vectors), "filter-reset ERET preserves SIMD", mode);
        cpu.pc_state->ucode_count = cpu.pc_state->ijc_keyed_count = 0;
        /* A flush must make a previously valid continuation unavailable. */
        hv_flush_blocks(&machine);
        cpu.el = cpu.spsel = 1;
        cpu.spsr_el1 = 0;
        cpu.elr_el1 = CODE + 4;
        cpu.helper_ret = 0;
        HvHelperInfo eret = {.pc = kernel + 0x400, .insn = 0xd69f03e0, .op = HV_OP_ERET};
        check(hv_helper(&cpu, &eret) == 1 && !cpu.helper_ret, "resume after code cache flush", mode);
    }
    hv_android_counter_hz = saved_hz;
    puts("Real SVC/ERET round trips, SIMD preservation and flush cases complete");
}

static void exception_gpr_run(unsigned mode, unsigned fast, Result *result) {
    const uint64_t kernel = 0xffff800000010000ull;
    const unsigned regs[] = {20, 21, 22, 23, 24, 25, 26, 27, 29};
    const unsigned rounds = 64;
    hv_flush_blocks(&machine);
    unsigned n = 0;
    for (unsigned i = 0; i < 9; i++) code[n++] = 0x91000000u | (i + 1) << 10 | regs[i] << 5 | regs[i];
    code[n++] = 0xd4000001; /* SVC after modifying every deferred register. */
    for (unsigned i = 0; i < 9; i++) code[n++] = 0x91000000u | (i + 5) << 10 | regs[i] << 5 | regs[i];
    if (mode == 1) code[n++] = 0xf9000020u | regs[0]; /* STR X20,[X1]: full MMIO helper after light ERET. */
    code[n++] = 0xf100054a; /* SUBS X10,X10,#1 */
    code[n] = 0x54000001u | ((uint32_t)(-(int)n) & 0x7ffffu) << 5;
    n++;
    unsigned handler = (8192 + 0x400) / 4;
    for (unsigned i = 0; i < 9; i++)
        code[handler + i] = 0x91000000u | (i + 3) << 10 | regs[i] << 5 | regs[i];
    code[handler + 9] = 0xd69f03e0;
    reset(0);
    table_used = 0;
    cpu.ttbr0_el1 = table_alloc();
    cpu.ttbr1_el1 = table_alloc();
    map_page(cpu.ttbr0_el1, CODE, CODE, 1);
    map_page(cpu.ttbr0_el1, DEVICE, DEVICE, 1);
    map_page(cpu.ttbr1_el1, kernel, CODE + 8192, 0);
    cpu.mair_el1 = 0xff;
    cpu.tcr_el1 = 16 | 16ull << 16 | 2ull << 30 | 5ull << 32;
    cpu.sctlr_el1 |= 1;
    cpu.vbar_el1 = kernel;
    machine.chain = mode != 3;
    machine.stop_pc = CODE + n * 4;
    machine.stop_pc2 = 0;
    cpu.x[1] = DEVICE;
    cpu.x[10] = 2;
    hv_android_counter_hz = fast ? 24000000 : 0;
    assert(hv_run(&cpu) == HV_EXIT_HALT); /* Cache user, handler and continuation entries. */
    if (mode == 2) {
        hv_ijc_reset(&cpu, 0);
        hv_ijc_reset(&cpu, 1);
        memset(cpu.pc_state->ijc_keyed, 0, sizeof cpu.pc_state->ijc_keyed);
        cpu.pc_state->ijc_keyed_count = 1u << 17;
    }
    uint64_t initial[31];
    for (unsigned i = 0; i < 31; i++) cpu.x[i] = 0x9876000000000000ull + i * 0x10101;
    cpu.x[1] = DEVICE;
    cpu.x[10] = rounds;
    memcpy(initial, cpu.x, sizeof initial);
    cpu.pc = CODE;
    cpu.timer_due = 0;
    cpu.exit_req = 0;
    io_reads = io_writes = 0;
    memset(io_data, 0, sizeof io_data);
    memset(data, 0, sizeof data);
    uint64_t light = cpu.pc_state->perf.light_resumes;
    assert(hv_run(&cpu) == HV_EXIT_HALT);
    for (unsigned i = 0; i < 31; i++) {
        uint64_t expected = initial[i];
        if (i == 10) expected = 0;
        for (unsigned j = 0; j < 9; j++)
            if (i == regs[j]) expected += (uint64_t)rounds * (3 * j + 9);
        check(cpu.x[i] == expected, "exception architectural state with live callee registers", mode * 32 + i);
    }
    check(io_writes == (mode == 1 ? rounds : 0) &&
        (mode != 1 || io_data[0] == cpu.x[20]), "full helper sees deferred architectural state after light return", mode);
    uint64_t transitions = cpu.pc_state->perf.light_resumes - light;
    check(fast && mode != 3 ? transitions >= 2 * rounds - 4 : transitions == 0,
        "deferred-register exception light/fallback coverage", mode);
    capture(result, data);
    cpu.pc_state->ucode_count = cpu.pc_state->ijc_keyed_count = 0;
}

static void exception_gpr_tests(void) {
    uint64_t saved_hz = hv_android_counter_hz;
    int saved_map = hv_knob[HV_K_NATIVE_MAP], saved_layout = hv_tlb_tmajor;
    static Result baseline, native;
    unsigned cases = 0;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned mapped = 0; mapped < 2; mapped++) {
            hv_knob[HV_K_NATIVE_MAP] = mapped;
            for (unsigned mode = 0; mode < 4; mode++) {
                exception_gpr_run(mode, 0, &baseline);
                exception_gpr_run(mode, 1, &native);
                check(!memcmp(&baseline, &native, sizeof native),
                    "deferred exception architectural state matches full save", layout * 8 + mapped * 4 + mode);
                cases++;
            }
        }
    }
    hv_android_counter_hz = saved_hz;
    hv_knob[HV_K_NATIVE_MAP] = saved_map;
    hv_tlb_tmajor = saved_layout;
    printf("PASS: %u live callee-register SVC/ERET differential cases, full MMIO helpers, filter resets and forced fallback\n",
        cases);
}

/* C-level preflight coverage complements the assembly round trips above: all
   misses must leave architectural state untouched, including both SP banks. */
static void prepare_exception(unsigned kind, unsigned mode, unsigned fpen, HvHelperInfo *info) {
    reset(kind ? (mode % 3 ? 1 : 0) : 1);
    machine.chain = 1;
    machine.stop_pc = ~0ull;
    machine.stop_pc2 = ~4ull;
    machine.log = machine.trace = 0;
    cpu.pc_state->irq_line = cpu.pc_state->fiq_line = 0;
    if (mode >= 20) cpu.pc_state->irq_line = cpu.pc_state->fiq_line = 1;
    cpu.timer_due = ~0ull;
    machine.flush_pending = machine.stw_active = 0;
    cpu.cpacr_el1 = fpen << 20;
    cpu.pstate_extra = (1ull << 12) | (1ull << 24) | HV_PSTATE_PAN;
    cpu.sp = DATA + 768;
    cpu.sp_el0 = DATA + 512;
    cpu.sp_el1 = DATA + 256;
    cpu.daif = 1u << 8; /* PSTATE.A */
    cpu.far_el1 = 0x1234567890ull;
    cpu.excl_addr = DATA + 128;
    cpu.excl_size = 8;
    cpu.vbar_el1 = 0xffff800000010000ull;
    *info = (HvHelperInfo){.pc = CODE, .insn = kind ? 0xd4024681 : 0xd69f03e0,
        .op = kind ? HV_OP_EXCEPTION : HV_OP_ERET};
    if (kind) {
        cpu.spsel = mode % 3 == 2;
        cpu.sctlr_el1 = (cpu.sctlr_el1 & ~((1ull << 23) | (1ull << 44))) |
            ((uint64_t)(mode / 3 & 1) << 23) | ((uint64_t)(mode / 6 & 1) << 44);
        if (mode / 12 & 1) cpu.pstate_extra &= ~HV_PSTATE_PAN;
    } else {
        static const unsigned modes[] = {0, 1, 4, 5, 8, 9, 12, 13, 0x10, 0x1f};
        cpu.spsr_el1 = modes[mode % 10] | 0x60000000ull |
            ((mode / 10 & 1) ? HV_PSTATE_PAN : 0) |
            ((mode / 20 & 1) ? HV_PSTATE_DAIF : 0) | (1ull << 12) | (1ull << 24);
        cpu.elr_el1 = mode % 10 < 2 ? CODE + 4 : cpu.vbar_el1 + 0x800;
    }
}

static void seed_resume(uint64_t target, unsigned flags, unsigned way) {
    uint64_t tag = target ^ cpu.ijc_salt[flags & HV_BLOCK_EL1];
    uint64_t *entry = cpu.pc_state->ijc + (size_t)flags * (HV_IJC_TABLE_BYTES / 8) +
        (size_t)hv_ijc_index(tag) * 2;
    entry[0] = entry[2] = 0;
    entry[way * 2] = tag;
    entry[way * 2 + 1] = 0x12340000; /* compared only: these direct C tests never jump to it */
}

static void exception_light_tests(void) {
    uint64_t saved_hz = hv_android_counter_hz;
    hv_android_counter_hz = 24000000;
    for (unsigned kind = 0; kind < 2; kind++)
        for (unsigned mode = 0; mode < (kind ? 24u : 40u); mode++)
            for (unsigned fpen = 0; fpen < 4; fpen++) {
                HvHelperInfo info;
                prepare_exception(kind, mode, fpen, &info);
                if (kind) assert(hv_exception_insn(&cpu, info.insn, info.pc));
                else hv_eret(&cpu);
                Result expected, actual;
                capture(&expected, data);
                uint32_t flags = hv_block_state_flags(&cpu, cpu.el, cpu.spsel, cpu.pstate_extra);
                prepare_exception(kind, mode, fpen, &info);
                seed_resume(expected.pc, flags, mode & 1);
                unsigned changes = cpu.pc_state->run_stats.nelchg;
                uint64_t light = cpu.pc_state->perf.light_resumes;
                uint64_t calls = cpu.pc_state->perf.helper_calls[info.op];
                unsigned detail = kind * 1000 + mode * 4 + fpen;
                check(hv_exception_light(&cpu, &info), "light exception cache hit", detail);
                capture(&actual, data);
                check(!memcmp(&expected, &actual, sizeof expected),
                    "light exception differential architectural state", detail);
                check(cpu.helper_ret == 0x12340000 && cpu.exit_reason == HV_EXIT_BRANCH &&
                    cpu.pc_state->run_stats.nelchg == changes + 1 &&
                    cpu.pc_state->perf.light_resumes == light + 1 &&
                    cpu.pc_state->perf.helper_calls[info.op] == calls + 1,
                    "light exception commits and counts once", detail);
            }
    for (unsigned guard = 0; guard < 23; guard++) {
        HvHelperInfo info;
        prepare_exception(0, 0, 3, &info); /* ERET to unmasked EL0 */
        uint32_t flags = hv_block_state_flags(&cpu, 0, 0, cpu.spsr_el1);
        seed_resume(cpu.elr_el1, flags, 0);
        hv_android_counter_hz = 24000000;
        switch (guard) {
        case 0: hv_android_counter_hz = 0; break;
        case 1: machine.chain = 0; break;
        case 2: machine.trace = 1; break;
        case 3: machine.log = 2; break;
        case 4: cpu.exit_req = 1; break;
        case 5: machine.flush_pending = 1; break;
        case 6: machine.stw_active = 1; break;
        case 7: cpu.pc_state->irq_line = 1; break;
        case 8: cpu.pc_state->fiq_line = 1; break;
        case 9: cpu.timer_due = 1; break;
        case 10: machine.stop_pc = cpu.elr_el1; break;
        case 11: machine.stop_pc2 = cpu.elr_el1; break;
        case 12: cpu.halted = 1; break;
        case 13: cpu.off = 1; break;
        case 14: cpu.elr_el1 |= 1ull << 55; break;
        case 15: cpu.elr_el1 += 2; break;
        case 16: hv_ijc_reset(&cpu, 0); break;
        case 17: cpu.elr_el1 += 4; break;
        case 18:
            hv_ijc_reset(&cpu, 0);
            cpu.pc_state->ijc_keyed_count = 1u << 17;
            break;
        case 19:
            hv_ijc_reset(&cpu, 0);
            cpu.pc_state->ucode_count = (1u << HV_UCODE_BITS) / 2;
            break;
        case 20: info.op = HV_OP_EXCEPTION; info.insn = 0xd4000002; break; /* HVC */
        case 21: info.op = HV_OP_EXCEPTION; info.insn = 0xd4200000; break; /* BRK */
        case 22: info.op = HV_OP_MRS; break;
        }
        Result before, after;
        capture(&before, data);
        uint64_t ret = cpu.helper_ret, light = cpu.pc_state->perf.light_resumes;
        uint64_t calls = cpu.pc_state->perf.helper_calls[info.op];
        unsigned changes = cpu.pc_state->run_stats.nelchg;
        check(!hv_exception_light(&cpu, &info), "light exception mandatory fallback", guard);
        capture(&after, data);
        check(!memcmp(&before, &after, sizeof before) && cpu.helper_ret == ret &&
            cpu.pc_state->run_stats.nelchg == changes &&
            cpu.pc_state->perf.light_resumes == light &&
            cpu.pc_state->perf.helper_calls[info.op] == calls,
            "declined exception preserves architectural state and counters", guard);
        cpu.pc_state->ucode_count = cpu.pc_state->ijc_keyed_count = 0;
    }
    hv_android_counter_hz = saved_hz;
    machine.log = machine.trace = machine.flush_pending = machine.stw_active = 0;
    cpu.pc_state->irq_line = cpu.pc_state->fiq_line = 0;
    puts("Light exception PSTATE/SP/FPEN differential and mandatory fallback cases complete");
}

typedef struct {
    HvCpu *cpu;
    pthread_barrier_t *barrier;
    int result;
} Worker;

static void *atomic_worker(void *opaque) {
    Worker *worker = opaque;
    pthread_barrier_wait(worker->barrier);
    worker->result = hv_run(worker->cpu);
    return NULL;
}

static void atomic_tests(void) {
    static HvCpu second;
    const uint32_t program[] = {
        0xa9401e46, 0xaa0603e9, 0x910004dc, 0x910004fd, 0x4866fe5c,
        0xca060129, 0xb5ffff49, 0xf100054a, 0x54ffff01
    }; /* LDP; stage expected/replacement; CASPAL; retry; decrement iteration count */
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_flush_blocks(&machine);
        memcpy(code, program, sizeof program);
        reset(1);
        hv_cpu_reset_index(&second, &machine, 1);
        machine.chain = 1;
        machine.stop_pc = CODE + sizeof program;
        memset(data, 0, sizeof data);
        HvCpu *cpus[] = {&cpu, &second};
        uint64_t helpers[2];
        for (unsigned i = 0; i < 2; i++) {
            cpus[i]->pc = CODE;
            cpus[i]->x[0] = 0xfeed1234;
            cpus[i]->x[1] = 0xbeef5678;
            cpus[i]->x[10] = 10000;
            cpus[i]->x[18] = DATA + 128;
            cpus[i]->pc_state->last_refill_key = 0;
            helpers[i] = cpus[i]->pc_state->perf.helper_calls[HV_OP_MEM];
        }
        hv_knob[HV_K_TEST2] = layout;
        pthread_barrier_t barrier;
        assert(!pthread_barrier_init(&barrier, NULL, 3));
        pthread_t threads[2];
        Worker workers[] = {{&cpu, &barrier, 0}, {&second, &barrier, 0}};
        for (unsigned i = 0; i < 2; i++) assert(!pthread_create(&threads[i], NULL, atomic_worker, &workers[i]));
        pthread_barrier_wait(&barrier);
        for (unsigned i = 0; i < 2; i++) assert(!pthread_join(threads[i], NULL));
        uint64_t pair[2];
        memcpy(pair, data + 128, sizeof pair);
        check(pair[0] == 20000 && pair[1] == 20000, "two-vCPU CASP atomic increment", layout);
        for (unsigned i = 0; i < 2; i++) {
            check(workers[i].result == HV_EXIT_HALT && !cpus[i]->x[10]
                && cpus[i]->x[0] == 0xfeed1234 && cpus[i]->x[1] == 0xbeef5678,
                "concurrent CASP preserves borrowed registers", layout * 2 + i);
            check(cpus[i]->pc_state->perf.helper_calls[HV_OP_MEM] == helpers[i],
                "concurrent CASP stays inline", layout * 2 + i);
        }
        pthread_barrier_destroy(&barrier);
    }
    machine.cpus[1] = NULL;
    machine.ncpus = 1;
    puts("Concurrent CASP increments complete");
}

static void histogram_tests(void) {
    reset(1);
    hv_sysreg_hot_reset();
    machine.stats_interval = 0;
    HvHelperInfo info = {.pc = CODE, .insn = 0xd5200000u | SR(3,0,1,0,1) << 5, .op = HV_OP_MRS};
    for (unsigned i = 0; i < 100; i++) assert(!hv_helper(&cpu, &info));
    info.insn &= ~(1u << 21);
    info.op = HV_OP_MSR;
    for (unsigned i = 0; i < 11; i++) assert(!hv_helper(&cpu, &info));
    uint32_t key[5];
    uint64_t reads[5], writes[5];
    check(hv_sysreg_hot(key, reads, writes, 5) == 1 && key[0] == SR(3,0,1,0,1)
        && reads[0] == 100 && writes[0] == 11, "Android system register counts without --stats", 0);
    hv_sysreg_hot_reset();
    check(!hv_sysreg_hot(key, reads, writes, 5), "system register counters reset between sessions", 0);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 32u << 20));
    assert(!hv_machine_add_ram(&machine, CODE, sizeof code, code, 1));
    assert(!hv_machine_add_ram(&machine, DATA, sizeof data, data, 0));
    assert(!hv_machine_add_ram(&machine, PT, sizeof tables, tables, 0));
    assert(!hv_machine_add_mmio(&machine, DEVICE, 4096, NULL, device_read, device_write, "casp-test"));
    if (argc == 2 && !strcmp(argv[1], "--exception-gpr-only")) {
        exception_gpr_tests();
#ifdef HV_EXCEPTION_GPR_PROBE
        extern uint64_t hv_probe_calls, hv_probe_slots;
        check(hv_probe_calls > 0, "assembly probe observed exception preflights", 0);
#ifdef HV_EXCEPTION_GPR_REFERENCE
        check(hv_probe_slots == 0, "reference eagerly commits callee register slots", 0);
#else
        check(hv_probe_slots == 9 * hv_probe_calls, "optimized path leaves nine changed callee slots resident", 0);
#endif
        printf("PROBE preflights=%llu changed_resident_slots=%llu\n",
            (unsigned long long)hv_probe_calls, (unsigned long long)hv_probe_slots);
#endif
        printf("%u exception GPR checks, %u failures\n", checks, failures);
        hv_machine_free(&machine);
        return failures != 0;
    }
    casp_tests();
    sysreg_tests();
    resume_tests();
    syscall_tests();
    exception_gpr_tests();
    exception_light_tests();
    atomic_tests();
    histogram_tests();
    printf("Ordinary CASP full helpers: %llu; EL1 system register helpers: %llu\n",
        (unsigned long long)casp_normal_helpers, (unsigned long long)sysreg_el1_helpers);
    printf("Differential architectural state failures: %u\n", state_failures);
    printf("%u JIT fast-path checks, %u failures\n", checks, failures);
    hv_machine_free(&machine);
    return failures != 0;
}
