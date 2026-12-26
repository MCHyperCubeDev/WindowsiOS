#include "dispatch.h"
#include "classify.h"
#include "exception.h"
#include "memop.h"
#include "mmu.h"
#include "sysreg.h"
#include "desktop_log.h"
#include <unicorn/unicorn.h>
#include <unicorn/arm64.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uc_engine *engine;
    HvCpu *cpu;
    uc_hook block_hook, system_hooks[4], exception_hook, tlb_hook, invalid_hook;
    uint64_t blocks, deadline;
    struct { uint64_t va, pa; int valid; } fetch_pages[256];
    int state_changed, fatal, one, invalidate_tlb;
    unsigned system_faults;
    char error[192];
} CrossJit;

static int xreg(unsigned n) {
    return n < 29 ? UC_ARM64_REG_X0 + (int)n : n == 29 ? UC_ARM64_REG_X29 : UC_ARM64_REG_X30;
}
static void pull(CrossJit *jit) {
    HvCpu *cpu = jit->cpu;
    uc_engine *uc = jit->engine;
    for (unsigned i = 0; i < 31; i++) uc_reg_read(uc, xreg(i), &cpu->x[i]);
    for (unsigned i = 0; i < 32; i++) uc_reg_read(uc, UC_ARM64_REG_Q0 + i, &cpu->v[i]);
    uc_reg_read(uc, UC_ARM64_REG_PC, &cpu->pc);
    uc_reg_read(uc, UC_ARM64_REG_SP, &cpu->sp);
    uc_reg_read(uc, UC_ARM64_REG_SP_EL0, &cpu->sp_el0);
    uc_reg_read(uc, UC_ARM64_REG_SP_EL1, &cpu->sp_el1);
    uint32_t narrow = 0;
    uc_reg_read(uc, UC_ARM64_REG_NZCV, &narrow); cpu->nzcv = narrow;
    uc_reg_read(uc, UC_ARM64_REG_FPCR, &narrow); cpu->fpcr = narrow;
    uc_reg_read(uc, UC_ARM64_REG_FPSR, &narrow); cpu->fpsr = narrow;
    uc_reg_read(uc, UC_ARM64_REG_ELR_EL1, &cpu->elr_el1);
    uc_arm64_cp_reg sr = {.op0=3,.op1=0,.crn=4,.crm=0,.op2=0};
    if (!uc_reg_read(uc, UC_ARM64_REG_CP_REG, &sr)) cpu->spsr_el1 = sr.val;
    uint32_t pstate = 0;
    uc_reg_read(uc, UC_ARM64_REG_PSTATE, &pstate);
    cpu->el = (pstate >> 2) & 3;
    cpu->spsel = pstate & 1;
    cpu->daif = pstate & HV_PSTATE_DAIF;
    cpu->pstate_extra = pstate & ~(0xf0000000ull | HV_PSTATE_DAIF | 0xfull);
}

static void push(CrossJit *jit) {
    HvCpu *cpu = jit->cpu;
    uc_engine *uc = jit->engine;
    for (unsigned i = 0; i < 31; i++) uc_reg_write(uc, xreg(i), &cpu->x[i]);
    for (unsigned i = 0; i < 32; i++) uc_reg_write(uc, UC_ARM64_REG_Q0 + i, &cpu->v[i]);
    uint32_t pstate = (uint32_t)hv_pstate_get(cpu);
    uc_reg_write(uc, UC_ARM64_REG_PSTATE, &pstate);
    uc_reg_write(uc, UC_ARM64_REG_SP_EL0, &cpu->sp_el0);
    uc_reg_write(uc, UC_ARM64_REG_SP_EL1, &cpu->sp_el1);
    uc_reg_write(uc, UC_ARM64_REG_SP, &cpu->sp);
    uc_reg_write(uc, UC_ARM64_REG_PC, &cpu->pc);
    uint32_t narrow = (uint32_t)cpu->nzcv;
    uc_reg_write(uc, UC_ARM64_REG_NZCV, &narrow);
    narrow = (uint32_t)cpu->fpcr;
    uc_reg_write(uc, UC_ARM64_REG_FPCR, &narrow);
    narrow = (uint32_t)cpu->fpsr;
    uc_reg_write(uc, UC_ARM64_REG_FPSR, &narrow);
    uc_reg_write(uc, UC_ARM64_REG_CPACR_EL1, &cpu->cpacr_el1);
    uc_reg_write(uc, UC_ARM64_REG_ELR_EL1, &cpu->elr_el1);
    uc_arm64_cp_reg sr = {.op0=3,.op1=0,.crn=4,.crm=0,.op2=0,.val=cpu->spsr_el1};
    uc_reg_write(uc, UC_ARM64_REG_CP_REG, &sr);
}

static void stop_changed(CrossJit *jit) {
    jit->state_changed = 1;
    uc_emu_stop(jit->engine);
}

static bool translate_address(uc_engine *uc, uint64_t va, uc_mem_type type, uc_tlb_entry *entry, void *opaque) {
    CrossJit *jit = opaque;
    HvCpu *cpu = jit->cpu;
    /* A callback may request a different architectural state while TCG still
       unwinds its current instruction. Do not copy that old state back. */
    if (jit->state_changed) { uc_emu_stop(uc); return false; }
    uint32_t pstate = 0;
    uint64_t pc = 0;
    uc_reg_read(uc, UC_ARM64_REG_PSTATE, &pstate);
    uc_reg_read(uc, UC_ARM64_REG_PC, &pc);
    cpu->el = (pstate >> 2) & 3;
    cpu->pstate_extra = pstate & ~(0xf0000000ull | HV_PSTATE_DAIF | 0xfull);
    HvAccess access = type == UC_MEM_FETCH ? HV_ACC_EXEC : type == UC_MEM_WRITE ? HV_ACC_WRITE : HV_ACC_READ;
    HvWalk walk;
    hv_mmu_walk(cpu, va, access, cpu->el, &walk);
    if (walk.fsc) {
        pull(jit);
        static unsigned aborts;
        if (aborts++ < 16) hv_desktop_log("MMU", "abort PC=%llx VA=%llx access=%u fsc=%x EL=%u",
            (unsigned long long)pc, (unsigned long long)va, access, walk.fsc, cpu->el);
        if (getenv("HV_DESKTOP_TRACE_FAULTS")) {
            static unsigned count;
            if (count++ < 6) hv_desktop_log("MMU", "fault VA=%llx PC=%llx fsc=%x TCR=%llx TTBR=%llx",
                (unsigned long long)va, (unsigned long long)pc, walk.fsc,
                (unsigned long long)cpu->tcr_el1, (unsigned long long)cpu->ttbr0_el1);
        }
        hv_raise_abort(cpu, access == HV_ACC_EXEC, va, walk.fsc, access == HV_ACC_WRITE, 0, pc);
        stop_changed(jit);
        jit->invalidate_tlb = 1;
        return false;
    }
    if (getenv("HV_DESKTOP_TRACE_FAULTS")) {
        static unsigned translations;
        if (translations++ < 8) hv_desktop_log("MMU", "map VA=%llx -> PA=%llx block=%llx perms=%u%u%u",
            (unsigned long long)va, (unsigned long long)walk.pa,
            (unsigned long long)walk.block_size, walk.r, walk.w, walk.x);
    }
    entry->paddr = walk.pa & ~4095ull;
    if (access == HV_ACC_EXEC) {
        unsigned slot = (va >> 12) & 255;
        jit->fetch_pages[slot].va = va & ~4095ull;
        jit->fetch_pages[slot].pa = entry->paddr;
        jit->fetch_pages[slot].valid = 1;
    }
    entry->perms = 0;
    const HvAccess kinds[] = {HV_ACC_READ, HV_ACC_WRITE, HV_ACC_EXEC};
    const unsigned permissions[] = {UC_PROT_READ, UC_PROT_WRITE, UC_PROT_EXEC};
    for (unsigned i = 0; i < 3; i++) {
        HvWalk candidate;
        hv_mmu_walk(cpu, va, kinds[i], cpu->el, &candidate);
        if (!candidate.fsc && (candidate.pa & ~4095ull) == entry->paddr) entry->perms |= permissions[i];
    }
    return true;
}

static uint64_t mmio_read(uc_engine *uc, uint64_t offset, unsigned size, void *opaque) {
    HvMmio *region = opaque;
    (void)uc;
    uint64_t value = ~0ull;
    HvCpu *cpu = hv_self;
    if (cpu) hv_phys_read(cpu->m, region->pa + offset, &value, size);
    return value;
}
static void mmio_write(uc_engine *uc, uint64_t offset, unsigned size, uint64_t value, void *opaque) {
    HvMmio *region = opaque;
    (void)uc;
    HvCpu *cpu = hv_self;
    if (cpu) hv_phys_write(cpu->m, region->pa + offset, &value, size);
}

static bool invalid_memory(uc_engine *uc, uc_mem_type type, uint64_t address,
                           int size, int64_t value, void *opaque) {
    CrossJit *jit = opaque;
    (void)value; (void)uc;
    if (jit->state_changed) return false;
    pull(jit);
    snprintf(jit->error, sizeof jit->error,
        "Unmapped guest access: type=%u address=%llx size=%d PC=%llx SP=%llx",
        type, (unsigned long long)address, size, (unsigned long long)jit->cpu->pc,
        (unsigned long long)jit->cpu->sp);
    jit->fatal = HV_EXIT_UNSUPPORTED;
    return false;
}

static uint32_t system_instruction(uc_engine *uc, uc_arm64_reg reg, const uc_arm64_cp_reg *sr, void *opaque) {
    CrossJit *jit = opaque;
    pull(jit);
    HvCpu *cpu = jit->cpu;
    uint64_t pc = cpu->pc;
    uint32_t insn;
    unsigned slot = (pc >> 12) & 255;
    int fetched = jit->fetch_pages[slot].valid &&
        jit->fetch_pages[slot].va == (pc & ~4095ull);
    if (fetched) fetched = !hv_phys_read(cpu->m, jit->fetch_pages[slot].pa + (pc & 4095), &insn, 4);
    if (!fetched && hv_vmem_xfer(cpu, pc, &insn, sizeof insn, 0, cpu->el, pc)) {
        stop_changed(jit);
        return 1;
    }
    (void)reg; (void)sr; (void)uc;
    int result;
    if (hv_classify(insn) == HV_INSN_SYS)
        result = hv_sysreg_sys(cpu, insn, pc);
    else if ((insn >> 21) & 1)
        result = hv_sysreg_mrs(cpu, insn, pc);
    else result = hv_sysreg_msr(cpu, insn, pc);
    if (result && jit->system_faults++ < 8)
        hv_desktop_log("JIT", "System instruction fault: PC=%llx insn=%08x ESR=%llx vector=%llx",
            (unsigned long long)pc, insn, (unsigned long long)cpu->esr_el1,
            (unsigned long long)cpu->pc);
    /* Preserve cached instruction translations during firmware's TCR -> TTBR
     * switch. Flushing on every helper makes the intermediate regime unbootable. */
    unsigned crn = (insn >> 12) & 15;
    if ((hv_classify(insn) == HV_INSN_SYS && (crn == 8 || crn == 9)) ||
        (insn & 0xffffffe0u) == 0xd5182000u ||
        (insn & 0xffffffe0u) == 0xd5182020u)
        jit->invalidate_tlb = 1;
    if (getenv("HV_DESKTOP_TRACE_FAULTS") && !((insn >> 21) & 1)) {
        static unsigned traced;
        if (traced++ < 256) hv_desktop_log("SYS", "PC=%llx insn=%08x rt=%u value=%llx TCR=%llx TTBR=%llx",
            (unsigned long long)pc, insn, insn & 31,
            (unsigned long long)((insn & 31) < 31 ? cpu->x[insn & 31] : 0), (unsigned long long)cpu->tcr_el1,
            (unsigned long long)cpu->ttbr0_el1);
    }
    if (!result) cpu->pc = pc + 4;
    /* TCG can terminate a TB for a system register absent from its CPU model.
       Skipping that exception inline does not advance PC; resume explicitly. */
    unsigned sysreg = (insn >> 5) & 0xffff;
    int gic = sysreg == ((3u << 14) | (4u << 7) | (6u << 3)) ||
        ((sysreg >> 14) == 3 && ((sysreg >> 11) & 7) == 0 &&
         ((sysreg >> 7) & 15) == 12 && ((sysreg >> 3) & 15) >= 8);
    uint32_t opcode = insn & 0xffffffe0u;
    int state_write = !((insn >> 21) & 1) &&
        (opcode == 0xd51b4220u || /* DAIF */
         opcode == 0xd5184200u || /* SPSel */
         opcode == 0xd5184260u || /* PAN */
         opcode == 0xd5184280u);  /* UAO */
    if (!result && !jit->invalidate_tlb && !gic && !state_write) {
        unsigned rt = insn & 31;
        if ((insn >> 21) & 1) {
            if (rt < 31) uc_reg_write(uc, xreg(rt), &cpu->x[rt]);
        } else {
            /* HvCpu and TCG both own these registers; keep the execution copy
               current before the next callback pulls it back into HvCpu. */
            uint32_t narrow;
            switch (opcode) {
            case 0xd5181040u: uc_reg_write(uc, UC_ARM64_REG_CPACR_EL1, &cpu->cpacr_el1); break;
            case 0xd5184020u: uc_reg_write(uc, UC_ARM64_REG_ELR_EL1, &cpu->elr_el1); break;
            case 0xd5184000u: {
                uc_arm64_cp_reg spsr = {.op0=3,.op1=0,.crn=4,.crm=0,.op2=0,.val=cpu->spsr_el1};
                uc_reg_write(uc, UC_ARM64_REG_CP_REG, &spsr); break;
            }
            case 0xd5184100u: uc_reg_write(uc, UC_ARM64_REG_SP_EL0, &cpu->sp_el0); break;
            case 0xd51b4200u:
                narrow = (uint32_t)cpu->nzcv; uc_reg_write(uc, UC_ARM64_REG_NZCV, &narrow); break;
            case 0xd51b4400u:
                narrow = (uint32_t)cpu->fpcr; uc_reg_write(uc, UC_ARM64_REG_FPCR, &narrow); break;
            case 0xd51b4420u:
                narrow = (uint32_t)cpu->fpsr; uc_reg_write(uc, UC_ARM64_REG_FPSR, &narrow); break;
            }
        }
        return 1;
    }
    stop_changed(jit);
    return 1;
}

static uint32_t read_system_instruction(uc_engine *uc, uc_arm64_reg reg,
                                        const uc_arm64_cp_reg *sr, void *opaque) {
    CrossJit *jit = opaque;
    HvCpu *cpu = jit->cpu;
    /* Firmware polls these registers constantly. Their values are owned by the
       board, so no GPR/SIMD spill or guest instruction fetch is needed at EL1. */
    int counter = sr->op0 == 3 && sr->op1 == 3 && sr->crn == 14 &&
        ((sr->crm == 0 && (sr->op2 <= 2 || sr->op2 == 5 || sr->op2 == 6)) ||
         ((sr->crm == 2 || sr->crm == 3) && sr->op2 <= 2));
    if (counter) {
        uint32_t pstate = 0;
        uc_reg_read(uc, UC_ARM64_REG_PSTATE, &pstate);
        if (((pstate >> 2) & 3) == 1) {
            unsigned rt = reg >= UC_ARM64_REG_X0 && reg <= UC_ARM64_REG_X28 ?
                (unsigned)(reg - UC_ARM64_REG_X0) :
                reg == UC_ARM64_REG_X29 ? 29 : reg == UC_ARM64_REG_X30 ? 30 : 31;
            if (rt == 31 && reg != UC_ARM64_REG_XZR) return system_instruction(uc, reg, sr, opaque);
            uint32_t insn = 0xd5200000u | sr->op0 << 19 | sr->op1 << 16 |
                sr->crn << 12 | sr->crm << 8 | sr->op2 << 5 | rt;
            cpu->el = 1;
            hv_sysreg_mrs(cpu, insn, cpu->pc);
            if (rt < 31) uc_reg_write(uc, reg, &cpu->x[rt]);
            return 1;
        }
    }
    return system_instruction(uc, reg, sr, opaque);
}

static void exception(uc_engine *uc, uint32_t number, void *opaque) {
    CrossJit *jit = opaque;
    pull(jit);
    HvCpu *cpu = jit->cpu;
    uint32_t insn = 0;
    uint64_t pc = cpu->pc;
    uint64_t pa;
    if (!hv_mmu_access(cpu, pc, HV_ACC_EXEC, cpu->el, &pa)) hv_phys_read(cpu->m, pa, &insn, 4);
    if ((insn & 0xff000000u) != 0xd4000000u && pc >= 4) {
        uint32_t previous = 0;
        if (!hv_mmu_access(cpu, pc - 4, HV_ACC_EXEC, cpu->el, &pa))
            hv_phys_read(cpu->m, pa, &previous, 4);
        if ((previous & 0xff000000u) == 0xd4000000u) insn = previous, pc -= 4;
    }
    if (hv_classify(insn) == HV_INSN_ERET) hv_eret(cpu);
    else if ((insn & 0xff000000u) == 0xd4000000u) {
        // A handled HVC/SMC returns to the next instruction, like the ARM64 emitter.
        if (!hv_exception_insn(cpu, insn, pc)) cpu->pc = pc + 4;
    }
    else {
        snprintf(jit->error, sizeof jit->error, "Unhandled AArch64 exception %u at %llx (%08x)",
            number, (unsigned long long)pc, insn);
        jit->fatal = HV_EXIT_UNSUPPORTED;
    }
    (void)uc;
    jit->invalidate_tlb = 1;
    stop_changed(jit);
}

static void block(uc_engine *uc, uint64_t address, uint32_t size, void *opaque) {
    CrossJit *jit = opaque;
    HvCpu *cpu = jit->cpu;
    (void)size;
    jit->blocks++;
    if (address == cpu->m->stop_pc || address == cpu->m->stop_pc2 ||
        __atomic_load_n(&cpu->exit_req, __ATOMIC_ACQUIRE) || cpu->halted || cpu->off ||
        (jit->one && jit->blocks > 1) || !(jit->blocks & 63)) uc_emu_stop(uc);
}

static CrossJit *initialize(HvCpu *cpu) {
    CrossJit *jit = cpu->pc_state->cross_jit;
    if (jit) return jit;
    jit = calloc(1, sizeof *jit);
    if (!jit) return NULL;
    jit->cpu = cpu;
    if (uc_open(UC_ARCH_ARM64, UC_MODE_ARM, &jit->engine)) goto fail;
    uint32_t cache_bytes = cpu->m->cross_jit_cache_bytes ? cpu->m->cross_jit_cache_bytes : 256u << 20;
    if (uc_ctl_set_tcg_buffer_size(jit->engine, cache_bytes)) goto fail;
    if (uc_ctl_set_cpu_model(jit->engine, UC_CPU_ARM64_MAX)) goto fail;
    if (uc_ctl_set_page_size(jit->engine, 4096)) goto fail;
    if (uc_ctl_tlb_mode(jit->engine, UC_TLB_VIRTUAL)) goto fail;
    if (uc_ctl_exits_enable(jit->engine)) goto fail;
    for (int i = 0; i < cpu->m->nram; i++) {
        HvRam *ram = &cpu->m->ram[i];
        if (uc_mem_map_ptr(jit->engine, ram->pa, ram->size, UC_PROT_ALL, ram->host)) goto fail;
    }
    for (int i = 0; i < cpu->m->nmmio; i++) {
        HvMmio *region = &cpu->m->mmio[i];
        if (uc_mmio_map(jit->engine, region->pa, region->size, mmio_read, region, mmio_write, region)) goto fail;
    }
    if (uc_hook_add(jit->engine, &jit->block_hook, UC_HOOK_BLOCK, block, jit, 1, 0) ||
        uc_hook_add(jit->engine, &jit->exception_hook, UC_HOOK_INTR, exception, jit, 1, 0) ||
        uc_hook_add(jit->engine, &jit->invalid_hook, UC_HOOK_MEM_INVALID, invalid_memory, jit, 1, 0) ||
        uc_hook_add(jit->engine, &jit->tlb_hook, UC_HOOK_TLB_FILL, translate_address, jit, 1, 0)) goto fail;
    const int instructions[] = {UC_ARM64_INS_MRS, UC_ARM64_INS_MSR, UC_ARM64_INS_SYS, UC_ARM64_INS_SYSL};
    for (unsigned i = 0; i < 4; i++)
        if (uc_hook_add(jit->engine, &jit->system_hooks[i], UC_HOOK_INSN,
            i == 0 ? read_system_instruction : system_instruction, jit, 1, 0, instructions[i])) goto fail;
    uint32_t actual_bytes = 0;
    if (uc_ctl_get_tcg_buffer_size(jit->engine, &actual_bytes)) goto fail;
    cpu->m->cross_jit_cache_bytes = actual_bytes;
    hv_desktop_log("JIT", "TCG code cache requested=%u MiB actual=%u MiB",
                   cache_bytes >> 20, actual_bytes >> 20);
    cpu->pc_state->cross_jit = jit;
    return jit;
fail:
    if (jit->engine) uc_close(jit->engine);
    free(jit);
    return NULL;
}

static int run(HvCpu *cpu, int one) {
    CrossJit *jit = initialize(cpu);
    if (!jit) return HV_EXIT_UNSUPPORTED;
    hv_self = cpu;
    jit->one = one;
    jit->blocks = 0;
    jit->fatal = 0;
    jit->invalidate_tlb = 1;
    uint64_t exits[2];
    size_t nexits = 0;
    if (cpu->m->stop_pc && cpu->m->stop_pc != UINT64_MAX) exits[nexits++] = cpu->m->stop_pc;
    if (cpu->m->stop_pc2 && cpu->m->stop_pc2 != UINT64_MAX) exits[nexits++] = cpu->m->stop_pc2;
    if (uc_ctl_set_exits(jit->engine, exits, nexits)) return HV_EXIT_UNSUPPORTED;
    for (;;) {
        if (cpu->halted || cpu->pc == cpu->m->stop_pc || cpu->pc == cpu->m->stop_pc2) return HV_EXIT_HALT;
        if (jit->invalidate_tlb) {
            uc_ctl_flush_tlb(jit->engine);
            memset(jit->fetch_pages, 0, sizeof jit->fetch_pages);
            jit->invalidate_tlb = 0;
        }
        hv_cpu_process_requests(cpu);
        if (cpu->m->tick) cpu->timer_due = cpu->m->tick(cpu->m, cpu);
        hv_check_interrupts(cpu);
        __atomic_exchange_n(&cpu->exit_req, 0, __ATOMIC_ACQ_REL);
        push(jit);
        jit->state_changed = 0;
        uc_err status = uc_emu_start(jit->engine, cpu->pc, 0, 0, 0);
        if (!jit->state_changed) pull(jit);
        if (jit->fatal) {
            hv_desktop_log("JIT", "%s", jit->error);
            fprintf(stderr, "%s\n", jit->error);
            return jit->fatal;
        }
        if (status && !jit->state_changed) {
            hv_desktop_log("JIT", "Unicorn: %s, guest PC=%llx", uc_strerror(status),
                           (unsigned long long)cpu->pc);
            fprintf(stderr, "Windows x64 JIT: %s, guest PC=%llx\n", uc_strerror(status), (unsigned long long)cpu->pc);
            return HV_EXIT_UNSUPPORTED;
        }
        if (one && jit->blocks) return HV_EXIT_BRANCH;
    }
}
int hv_run(HvCpu *cpu) { return run(cpu, 0); }
int hv_run_one(HvCpu *cpu) { return run(cpu, 1); }
void hv_fp_enter(HvCpu *cpu) { (void)cpu; }
void hv_fp_leave(HvCpu *cpu) { (void)cpu; }
void hv_flush_blocks(HvMachine *machine) {
    for (int i = 0; i < machine->ncpus; i++) {
        CrossJit *jit = machine->percpu[i].cross_jit;
        if (jit) {
            uc_ctl_flush_tb(jit->engine);
            uc_ctl_flush_tlb(jit->engine);
        }
    }
    machine->stats.block_flushes++;
}
void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what) {
    hv_desktop_log("JIT", "%s at %llx", what, (unsigned long long)cpu->pc);
    fprintf(stderr, "Windows x64 JIT: %s at %llx\n", what, (unsigned long long)cpu->pc);
}
void hv_cross_jit_free(HvMachine *machine) {
    for (unsigned i = 0; i < HV_MAX_CPUS; i++) {
        CrossJit *jit = machine->percpu[i].cross_jit;
        if (jit) {
            uc_close(jit->engine);
            free(jit);
            machine->percpu[i].cross_jit = NULL;
        }
    }
}
