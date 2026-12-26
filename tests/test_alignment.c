#include "android_cpu.h"
#include "dispatch.h"
#include "exception.h"
#include "memop.h"
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { CODE = 0x10000, DATA = 0x20000, PT = 0x60000, VBAR = 0x50000 };
static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint32_t code[1024];
static _Alignas(16384) uint8_t data[8192];
static _Alignas(16384) uint64_t tables[2048];
static unsigned checks;

typedef struct {
    uint64_t x[31], sp, pc, nzcv, fpcr, fpsr, far, esr, elr, spsr, sp0, sp1;
    __uint128_t v[32];
    uint8_t memory[sizeof data];
    unsigned el, spsel;
} Result;

static void capture(Result *out) {
    memset(out, 0, sizeof *out);
    memcpy(out->x, cpu.x, sizeof cpu.x);
    memcpy(out->v, cpu.v, sizeof cpu.v);
    memcpy(out->memory, data, sizeof data);
    out->sp = cpu.sp; out->pc = cpu.pc; out->nzcv = cpu.nzcv;
    out->fpcr = cpu.fpcr; out->fpsr = cpu.fpsr;
    out->far = cpu.far_el1; out->esr = cpu.esr_el1;
    out->elr = cpu.elr_el1; out->spsr = cpu.spsr_el1;
    out->sp0 = cpu.sp_el0; out->sp1 = cpu.sp_el1;
    out->el = cpu.el; out->spsel = cpu.spsel;
}

static void prepare(unsigned level, uint64_t controls, unsigned rn, uint64_t base, int warm) {
    hv_cpu_reset(&cpu, &machine);
    cpu.el = cpu.spsel = level;
    cpu.pc = CODE;
    cpu.sctlr_el1 |= 1 | controls;
    cpu.cpacr_el1 = 3u << 20;
    cpu.mair_el1 = 0xff;
    cpu.tcr_el1 = 16 | 1u << 23 | 5ull << 32;
    cpu.ttbr0_el1 = PT;
    cpu.vbar_el1 = VBAR;
    cpu.far_el1 = 0x1234567890ull;
    cpu.esr_el1 = 0x1234;
    cpu.elr_el1 = 0x5678;
    cpu.nzcv = 0xa0000000;
    cpu.fpcr = 1u << 24;
    cpu.fpsr = 0x0800009f;
    for (unsigned r = 0; r < 31; r++) cpu.x[r] = 0x9988770000ull + r;
    for (unsigned r = 0; r < 32; r++) cpu.v[r] = ((__uint128_t)(0xabc000 + r) << 64) | (0x123000 + r);
    cpu.sp = cpu.sp_el0 = cpu.sp_el1 = DATA + 128;
    if (rn == 31) cpu.sp = cpu.sp_el0 = cpu.sp_el1 = base;
    else cpu.x[rn] = base;
    cpu.pc_state->last_refill_key = 0;
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (i * 73 + i / 5) & 255;
    hv_tlb_flush(&cpu);
    if (warm) {
        uint64_t physical;
        assert(!hv_mmu_access(&cpu, DATA, HV_ACC_READ, level, &physical));
        assert(!hv_mmu_access(&cpu, DATA, HV_ACC_WRITE, level, &physical));
        assert(!hv_mmu_access(&cpu, DATA + 4096, HV_ACC_READ, level, &physical));
        assert(!hv_mmu_access(&cpu, DATA + 4096, HV_ACC_WRITE, level, &physical));
    }
    machine.stop_pc = CODE + 4;
    machine.stop_pc2 = VBAR + (level ? 0x200 : 0x400);
}

static void oracle(const HvMemOp *op, unsigned level, uint64_t controls,
    uint64_t base, uint64_t va, unsigned fault) {
    checks++;
    if (!fault) {
        assert(cpu.pc == CODE + 4);
        assert(cpu.el == level && cpu.esr_el1 == 0x1234 && cpu.far_el1 == 0x1234567890ull);
        return;
    }
    assert(cpu.pc == machine.stop_pc2 && cpu.el == 1);
    assert(cpu.elr_el1 == CODE);
    assert(cpu.nzcv == 0xa0000000 && cpu.fpcr == (1u << 24) && cpu.fpsr == 0x0800009f);
    if (fault == 1) {
        assert(op->rn == 31 && (base & 15) && (controls & (level ? 1u << 3 : 1u << 4)));
        assert(cpu.esr_el1 == ((uint64_t)HV_EC_SP_ALIGN << 26 | 1u << 25));
        assert(cpu.far_el1 == 0x1234567890ull);
    } else {
        uint64_t ec = level ? HV_EC_DABT_SAME : HV_EC_DABT_LOWER;
        assert(cpu.esr_el1 == (ec << 26 | 1u << 25 | (uint64_t)op->store << 6 | HV_FSC_ALIGNMENT));
        assert(cpu.far_el1 == va);
    }
    for (unsigned r = 0; r < 31; r++)
        assert(cpu.x[r] == (op->rn == r ? base : 0x9988770000ull + r));
    for (unsigned r = 0; r < 32; r++)
        assert(cpu.v[r] == (((__uint128_t)(0xabc000 + r) << 64) | (0x123000 + r)));
    for (unsigned i = 0; i < sizeof data; i++) assert(data[i] == ((i * 73 + i / 5) & 255));
    assert((level ? cpu.sp_el1 : cpu.sp_el0) == (op->rn == 31 ? base : DATA + 128));
}

static void matrix(void) {
    const uint32_t instructions[] = {
        0xf9400002, 0xf9000002, /* LDR/STR X2 */
        0xa9401002, 0xa9001002, /* LDP/STP X2,X4 */
        0x3dc00002, 0x3d800002, /* LDR/STR Q2 */
        0xad401002, 0xad001002, /* LDP/STP Q2,Q4 */
        0x4c407c02, 0x4c007c02, /* LD1/ST1 V2.2D */
    };
    const uint64_t bases[] = {DATA + 128, DATA + 129, DATA + 136, DATA + 4088};
    static Result c_result, native;
    unsigned faults = 0, native_ok = 0;
    for (unsigned flat = 0; flat < 2; flat++) {
        hv_knob[HV_K_TEST2] = flat;
        for (unsigned layout = 0; layout < 2; layout++) {
            hv_tlb_tmajor = layout;
            for (unsigned i = 0; i < sizeof instructions / sizeof *instructions; i++)
                for (unsigned mode = 0; mode < (i < 8 ? 3u : 1u); mode++)
                    for (unsigned stack = 0; stack < 2; stack++) {
                        uint32_t insn = instructions[i] | (stack ? 31u << 5 : 0);
                        if (mode) {
                            if (i < 2) insn = (i ? 0xf8000002u : 0xf8400002u) |
                                16u << 12 | (mode == 1 ? 3u : 1u) << 10 | (stack ? 31u << 5 : 0);
                            else if (i < 4 || i >= 6)
                                insn = (insn & ~(3u << 23)) | (mode == 1 ? 3u : 1u) << 23 |
                                    (i >= 6 ? 1u : 2u) << 15;
                            else insn = (i == 5 ? 0x3c800002u : 0x3cc00002u) |
                                16u << 12 | (mode == 1 ? 3u : 1u) << 10 | (stack ? 31u << 5 : 0);
                        }
                        HvMemOp op;
                        assert(!hv_mem_decode(insn, &op));
                        code[0] = insn;
                        hv_flush_blocks(&machine);
                        for (unsigned level = 0; level < 2; level++)
                            for (unsigned bits = 0; bits < 8; bits++) {
                                uint64_t controls = (bits & 1 ? 1u << 1 : 0) |
                                    (bits & 2 ? 1u << 3 : 0) | (bits & 4 ? 1u << 4 : 0);
                                for (unsigned b = 0; b < sizeof bases / sizeof *bases; b++)
                                    for (unsigned warm = 0; warm < 2; warm++) {
                                        uint64_t base = bases[b], va = base + (op.mode == HV_ADDR_PRE ? op.imm : 0);
                                        unsigned fault = stack && (base & 15) &&
                                            (controls & (level ? 1u << 3 : 1u << 4)) ? 1 :
                                            (controls & 2) && (va & ((1u << op.size) - 1)) ? 2 : 0;
                                        prepare(level, controls, op.rn, base, warm);
                                        unsigned rc = hv_mem_emulate(&cpu, insn, CODE);
                                        assert(rc == !!fault);
                                        if (!rc) cpu.pc = CODE + 4;
                                        oracle(&op, level, controls, base, va, fault);
                                        capture(&c_result);
                                        prepare(level, controls, op.rn, base, warm);
                                        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                                        assert(hv_run(&cpu) == HV_EXIT_HALT);
                                        if (cpu.pc != (fault ? machine.stop_pc2 : CODE + 4))
                                            fprintf(stderr, "FAIL alignment outcome insn=%08x EL%u controls=%llx base=%llx expected_fault=%u pc=%llx esr=%llx flat=%u layout=%u warm=%u\n",
                                                insn, level, (unsigned long long)controls, (unsigned long long)base,
                                                fault, (unsigned long long)cpu.pc, (unsigned long long)cpu.esr_el1, flat, layout, warm);
                                        oracle(&op, level, controls, base, va, fault);
                                        capture(&native);
                                        if (memcmp(&c_result, &native, sizeof native)) {
                                            fprintf(stderr, "FAIL alignment state insn=%08x EL%u controls=%llx base=%llx flat=%u layout=%u warm=%u\n",
                                                insn, level, (unsigned long long)controls, (unsigned long long)base, flat, layout, warm);
                                            assert(0);
                                        }
                                        /* Structure transfers already use their existing full helper. */
                                        if (!fault && i < 8) {
                                            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
                                            native_ok++;
                                        }
                                        faults += !!fault;
                                    }
                            }
                    }
            printf("PASS: alignment matrix flat=%u layout=%u\n", flat, layout);
        }
    }
    hv_knob[HV_K_TEST2] = 0;
    printf("PASS: alignment oracle/differential matrix, %u fault cases and %u helper-free permitted transfers\n", faults, native_ok);
}

static void sctlr_transitions(void) {
    const uint64_t kernel_code = 0xffff000000000000ull | CODE;
    code[0] = 0xd5181003; /* msr sctlr_el1, x3 */
    code[1] = 0xf9400002; /* ldr x2, [x0] */
    code[2] = 0xd61f0020; /* br x1 */
    code[3] = 0xd65f03c0; /* ret x30 */
    hv_flush_blocks(&machine);
    prepare(1, 0, 0, DATA + 129, 1);
    cpu.tcr_el1 = 16 | 16u << 16 | 2ull << 30 | 5ull << 32;
    cpu.ttbr1_el1 = PT;
    machine.stop_pc = kernel_code + 8;
    /* First cache the unchecked target under the same low block flags. */
    cpu.pc = kernel_code + 4;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc);
    uint64_t base_control = cpu.sctlr_el1;
    uint64_t translations = machine.stats.translations;
    for (unsigned round = 0; round < 6; round++) {
        int enabled = !(round & 1);
        cpu.pc = kernel_code;
        cpu.x[0] = DATA + 129;
        cpu.x[3] = base_control | (enabled ? 2 : 0);
        cpu.esr_el1 = 0;
        cpu.far_el1 = 0;
        cpu.pstate_extra = 0;
        assert(hv_run(&cpu) == HV_EXIT_HALT);
        if (enabled) {
            assert(cpu.pc == machine.stop_pc2 && cpu.elr_el1 == kernel_code + 4);
            assert(cpu.esr_el1 == ((uint64_t)HV_EC_DABT_SAME << 26 | 1u << 25 | HV_FSC_ALIGNMENT));
            assert(cpu.far_el1 == DATA + 129);
        } else assert(cpu.pc == machine.stop_pc);
        checks++;
    }
    assert(machine.stats.translations > translations);
    puts("PASS: generated SCTLR writes retire unchecked IJC/return tags and select checked blocks across six toggles");

    /* Both halves and ASID-backed identities must be retired, even if A is
       the only changed bit. The tables themselves retain their original size. */
    prepare(1, 0, 0, DATA + 128, 0);
    uint64_t user_salt = cpu.ijc_salt[0], kernel_salt = cpu.ijc_salt[1];
    uint64_t user_returns = cpu.ret_salt[0], kernel_returns = cpu.ret_salt[1];
    cpu.x[3] = cpu.sctlr_el1 | 2 | 8 | 16;
    assert(!hv_sysreg_msr(&cpu, 0xd5181003, CODE));
    assert(cpu.ijc_salt[0] != user_salt && cpu.ijc_salt[1] != kernel_salt);
    assert(cpu.ret_salt[0] != user_returns && cpu.ret_salt[1] != kernel_returns);
    assert(cpu.exit_req);
    checks++;
}

static void stack_group_tests(void) {
    const uint32_t program[] = {
        0xf94003e2, /* ldr x2, [sp] */
        0xf90007e3, /* str x3, [sp, #8] */
        0x910023ff, /* add sp, sp, #8 */
        0xf94003e4, /* ldr x4, [sp]: SP fault even though the data is 8-byte aligned */
    };
    static Result baseline, native;
    unsigned count = 0;
    memcpy(code, program, sizeof program);
    hv_flush_blocks(&machine);
    for (unsigned flat = 0; flat < 2; flat++) {
        hv_knob[HV_K_TEST2] = flat;
        for (unsigned layout = 0; layout < 2; layout++) {
            hv_tlb_tmajor = layout;
            for (int groups = -1; groups <= 1; groups++)
                for (unsigned level = 0; level < 2; level++)
                    for (unsigned data_check = 0; data_check < 2; data_check++) {
                        uint64_t controls = (level ? 8 : 16) | (data_check ? 2 : 0);
                        prepare(level, controls, 31, DATA + 128, 1);
                        assert(!hv_mem_emulate(&cpu, program[0], CODE));
                        assert(!hv_mem_emulate(&cpu, program[1], CODE + 4));
                        cpu.sp += 8;
                        assert(hv_mem_emulate(&cpu, program[3], CODE + 12));
                        capture(&baseline);
                        prepare(level, controls, 31, DATA + 128, 1);
                        machine.stop_pc = CODE + sizeof program;
                        hv_knob[HV_K_GROUPS] = groups;
                        hv_flush_blocks(&machine);
                        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                        assert(hv_run(&cpu) == HV_EXIT_HALT);
                        capture(&native);
                        assert(!memcmp(&baseline, &native, sizeof native));
                        assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers + 1);
                        assert(cpu.elr_el1 == CODE + 12 && cpu.far_el1 == 0x1234567890ull);
                        assert(cpu.esr_el1 == ((uint64_t)HV_EC_SP_ALIGN << 26 | 1u << 25));
                        count++;
                    }
        }
    }
    hv_knob[HV_K_GROUPS] = hv_knob[HV_K_TEST2] = 0;
    hv_tlb_tmajor = 0;
    /* PRE can repair the effective address, but cannot repair the original SP
       for CheckSPAlignment. Conversely, a permitted writeback may misalign SP. */
    code[0] = 0xf840ffe2; /* ldr x2, [sp, #15]! */
    hv_flush_blocks(&machine);
    for (unsigned level = 0; level < 2; level++) {
        prepare(level, level ? 8 : 16, 31, DATA + 129, 1);
        assert(hv_run(&cpu) == HV_EXIT_HALT);
        assert(cpu.elr_el1 == CODE && cpu.esr_el1 >> 26 == HV_EC_SP_ALIGN);
        assert((level ? cpu.sp_el1 : cpu.sp_el0) == DATA + 129);
        count++;
    }
    checks += count;
    printf("PASS: %u SP pre-index/ordered-prefix checks across all grouping and code/TLB layouts\n", count);
}

static void per_cpu_alignment_states(void) {
    static HvCpu other;
    code[0] = 0xf9400002; /* ldr x2, [x0] */
    hv_flush_blocks(&machine);
    prepare(0, 0, 0, DATA + 129, 1);
    hv_cpu_reset_index(&other, &machine, 1);
    other.el = other.spsel = 0;
    other.sp = other.sp_el0 = DATA + 128;
    other.sctlr_el1 = cpu.sctlr_el1 | 2;
    other.cpacr_el1 = cpu.cpacr_el1;
    other.tcr_el1 = cpu.tcr_el1;
    other.ttbr0_el1 = cpu.ttbr0_el1;
    other.mair_el1 = cpu.mair_el1;
    other.vbar_el1 = VBAR;
    other.x[0] = DATA + 129;
    uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
    uint64_t expected;
    memcpy(&expected, data + 129, sizeof expected);
    for (unsigned i = 0; i < 1000; i++) {
        cpu.pc = CODE;
        assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == CODE + 4 && cpu.x[2] == expected);
        hv_sp_switch(&other, 0, 0);
        other.pstate_extra = 0;
        other.pc = CODE;
        assert(hv_run(&other) == HV_EXIT_HALT);
        assert(other.pc == machine.stop_pc2 && other.elr_el1 == CODE);
        assert(other.esr_el1 == ((uint64_t)HV_EC_DABT_LOWER << 26 | 1u << 25 | HV_FSC_ALIGNMENT));
        assert(other.far_el1 == DATA + 129);
    }
    assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers);
    machine.cpus[1] = NULL;
    machine.ncpus = 1;
    checks += 2000;
    puts("PASS: two vCPUs share guest PC/code with different SCTLR.A states across 2000 alternating executions");
}

static void aligned_group_tests(void) {
    const struct {
        const char *name;
        uint32_t insns[6];
        unsigned count, offset;
        int first_fault;
    } cases[] = {
        {"mixed element widths", {0x39400002, 0x79400403, 0xb9400404, 0xf9400405}, 4, 128, -1},
        {"nonzero residue", {0x39400002, 0xf8407003, 0xf800f004}, 3, 129, -1},
        {"negative offsets", {0xf85f8002, 0xf9400003, 0xf9000404}, 3, 128, -1},
        {"byte store then alignment fault", {0x39000002, 0xf9400003, 0xf9000404}, 3, 129, 1},
        {"incompatible element residues", {0xf9000002, 0xf8404003, 0xf9000804}, 3, 128, 1},
        {"unaligned first", {0xf9400002, 0xf9400403, 0xf9000804}, 3, 129, 0},
        {"page crossing aligned elements", {0xf9400002, 0xf9400403, 0xf9000804}, 3, 4088, -1},
        {"SIMD pair element alignment", {0xad401002, 0x3dc00805, 0xad011002}, 3, 128, -1},
        {"legacy postindex", {0xf8408402, 0xf8408403, 0xf8008404}, 3, 128, -1},
    };
    static Result baseline, native;
    unsigned count = 0;
    for (unsigned flat = 0; flat < 2; flat++) {
        hv_knob[HV_K_TEST2] = flat;
        for (unsigned layout = 0; layout < 2; layout++) {
            hv_tlb_tmajor = layout;
            for (int groups = -1; groups <= 1; groups++) {
                hv_knob[HV_K_GROUPS] = groups;
                for (unsigned level = 0; level < 2; level++)
                    for (unsigned warm = 0; warm < 2; warm++)
                        for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
                            memcpy(code, cases[i].insns, cases[i].count * sizeof *code);
                            hv_flush_blocks(&machine);
                            prepare(level, 2, 0, DATA + cases[i].offset, warm);
                            unsigned pc = 0;
                            for (; pc < cases[i].count; pc++) {
                                int rc = hv_mem_emulate(&cpu, code[pc], CODE + pc * 4);
                                if (rc) break;
                            }
                            assert((cases[i].first_fault < 0 && pc == cases[i].count) ||
                                pc == (unsigned)cases[i].first_fault);
                            if (pc == cases[i].count) cpu.pc = CODE + pc * 4;
                            else {
                                assert(cpu.esr_el1 >> 26 == (level ? HV_EC_DABT_SAME : HV_EC_DABT_LOWER));
                                assert((cpu.esr_el1 & 63) == HV_FSC_ALIGNMENT && cpu.elr_el1 == CODE + pc * 4);
                            }
                            capture(&baseline);
                            prepare(level, 2, 0, DATA + cases[i].offset, warm);
                            machine.stop_pc = CODE + cases[i].count * 4;
                            uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                            assert(hv_run(&cpu) == HV_EXIT_HALT);
                            capture(&native);
                            if (memcmp(&baseline, &native, sizeof native)) {
                                fprintf(stderr, "FAIL aligned group %s flat=%u layout=%u groups=%d EL%u warm=%u\n",
                                    cases[i].name, flat, layout, groups, level, warm);
                                assert(0);
                            }
                            assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers + (cases[i].first_fault >= 0));
                            count++;
                        }
            }
        }
    }
    hv_knob[HV_K_TEST2] = 0;
    hv_tlb_tmajor = 0;
    /* Six aligned loads must actually use a smaller grouped hot path. */
    uint64_t hot[3];
    for (int groups = -1; groups <= 1; groups++) {
        hv_knob[HV_K_GROUPS] = groups;
        for (unsigned i = 0; i < 6; i++) code[i] = 0xf9400002u | i << 10 | i;
        hv_flush_blocks(&machine);
        prepare(1, 2, 0, DATA + 128, 1);
        machine.stop_pc = CODE + 24;
        machine.stats_interval = 1;
        uint64_t words = machine.stats.words_inline;
        assert(hv_run(&cpu) == HV_EXIT_HALT);
        hot[groups + 1] = machine.stats.words_inline - words;
    }
    machine.stats_interval = 0;
    printf("BENCH aligned six loads hot_words disabled=%llu adjacent=%llu legacy=%llu\n",
        (unsigned long long)hot[0], (unsigned long long)hot[1], (unsigned long long)hot[2]);
    assert(hot[1] < hot[0] && hot[2] < hot[0]);
    hv_knob[HV_K_GROUPS] = 0;
    checks += count;
    printf("PASS: %u grouped alignment/residue/ordered-fault cases; both planners reduce checked hot code\n", count);
}

static void group_residue_sweep(void) {
    static Result baseline, native;
    unsigned count = 0;
    for (unsigned flat = 0; flat < 2; flat++) {
        hv_knob[HV_K_TEST2] = flat;
        for (unsigned layout = 0; layout < 2; layout++) {
            hv_tlb_tmajor = layout;
            for (int groups = 0; groups <= 1; groups++) {
                hv_knob[HV_K_GROUPS] = groups;
                for (unsigned pattern = 0; pattern < 32; pattern++) {
                    uint32_t program[4];
                    unsigned anchor = pattern & 15;
                    for (unsigned i = 0; i < 4; i++) {
                        unsigned size = (pattern + i * 3) % 5;
                        unsigned load = (pattern >> (i % 3)) & 1;
                        unsigned off = 16 + ((0u - anchor) & ((1u << size) - 1));
                        if ((pattern & 16) && i == 2 && size) off++;
                        unsigned rt = i == 0 ? 18 : i == 1 ? 28 : i + 2;
                        program[i] = (size == 4 ? 0x3c800000u : 0x38000000u | size << 30) |
                            load << 22 | off << 12 | rt;
                    }
                    memcpy(code, program, sizeof program);
                    hv_flush_blocks(&machine);
                    for (unsigned residue = 0; residue < 16; residue++) {
                        prepare(1, 2, 0, DATA + 128 + residue, 1);
                        unsigned first_fault = 4;
                        for (unsigned i = 0; i < 4; i++) {
                            HvMemOp op;
                            assert(!hv_mem_decode(program[i], &op));
                            int expected_fault = (cpu.x[0] + op.imm) & ((1u << op.size) - 1);
                            assert(hv_mem_emulate(&cpu, program[i], CODE + i * 4) == !!expected_fault);
                            if (expected_fault) { first_fault = i; break; }
                        }
                        if (first_fault == 4) cpu.pc = CODE + sizeof program;
                        else assert(cpu.elr_el1 == CODE + first_fault * 4 &&
                            (cpu.esr_el1 & 63) == HV_FSC_ALIGNMENT);
                        capture(&baseline);
                        prepare(1, 2, 0, DATA + 128 + residue, 1);
                        machine.stop_pc = CODE + sizeof program;
                        uint64_t helpers = cpu.pc_state->perf.helper_calls[HV_OP_MEM];
                        assert(hv_run(&cpu) == HV_EXIT_HALT);
                        capture(&native);
                        if (memcmp(&baseline, &native, sizeof native)) {
                            fprintf(stderr, "FAIL residue sweep flat=%u layout=%u groups=%d pattern=%u residue=%u first_fault=%u\n",
                                flat, layout, groups, pattern, residue, first_fault);
                            assert(0);
                        }
                        assert(cpu.pc_state->perf.helper_calls[HV_OP_MEM] == helpers + (first_fault < 4));
                        count++;
                    }
                }
            }
        }
    }
    hv_knob[HV_K_TEST2] = hv_knob[HV_K_GROUPS] = 0;
    hv_tlb_tmajor = 0;
    checks += count;
    printf("PASS: %u full-residue grouped scalar/SIMD checks preserve every committed prefix\n", count);
}

int main(int argc, char **argv) {
    char error[256];
    assert(!hv_android_cpu_check(error, sizeof error));
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 16u << 20));
    assert(!hv_machine_add_ram(&machine, CODE, sizeof code, code, 0));
    assert(!hv_machine_add_ram(&machine, DATA, sizeof data, data, 0));
    assert(!hv_machine_add_ram(&machine, PT, sizeof tables, tables, 0));
    tables[0] = (PT + 4096) | 3;
    tables[512] = (PT + 8192) | 3;
    tables[1024] = (PT + 12288) | 3;
    uint64_t attrs = 3u | 1u << 6 | 3u << 8 | 1u << 10;
    tables[1536 + CODE / 4096] = CODE | attrs | 1u << 7;
    tables[1536 + DATA / 4096] = DATA | attrs;
    tables[1536 + DATA / 4096 + 1] = (DATA + 4096) | attrs;
    if (argc == 2 && !strcmp(argv[1], "--groups-only")) {
        aligned_group_tests();
        group_residue_sweep();
        hv_machine_free(&machine);
        return 0;
    }
    if (argc != 2 || strcmp(argv[1], "--transitions-only")) matrix();
    sctlr_transitions();
    stack_group_tests();
    per_cpu_alignment_states();
    aligned_group_tests();
    group_residue_sweep();
    hv_machine_free(&machine);
    printf("PASS: %u independent alignment outcome checks\n", checks);
    return 0;
}
