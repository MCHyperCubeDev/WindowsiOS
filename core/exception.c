#include "exception.h"

#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "dispatch.h"
#include "mmu.h"
#include "translate.h"

/* Only EL0 and EL1 exist for the guest; HengeVM plays EL2 (PSCI over HVC, as
   QEMU's vmapple machine sets up) and there is no EL3. */

#define PSTATE_EXTRA_MASK ((1ull << 22) | (1ull << 23) | (1ull << 12) | (1ull << 24) | (1ull << 25))

uint64_t hv_pstate_get(HvCpu *cpu) {
    return (cpu->nzcv & 0xf0000000) | (cpu->daif & HV_PSTATE_DAIF) | (cpu->pstate_extra & PSTATE_EXTRA_MASK) |
           (uint64_t)cpu->el << 2 | (cpu->el ? cpu->spsel : 0);
}

void hv_sp_switch(HvCpu *cpu, uint32_t el, uint32_t spsel) {
    if (cpu->el == 0 || cpu->spsel == 0) cpu->sp_el0 = cpu->sp;
    else cpu->sp_el1 = cpu->sp;
    cpu->el = el;
    cpu->spsel = el ? spsel : 0;
    cpu->sp = cpu->spsel ? cpu->sp_el1 : cpu->sp_el0;
}

static void set_extra(HvCpu *cpu, uint64_t extra) {
    /* PAN selects a different TLB table (hv_tlb_table), so nothing to flush. */
    cpu->pstate_extra = extra;
}

static uint32_t return_el(uint64_t spsr) {
    uint32_t m = spsr & 0x1f;
    uint32_t el = (m >> 2) & 3;
    if ((m & 0x10) || el > 1) el = 1; /* AArch32 and EL2/EL3 do not exist: an illegal return, kept at EL1 */
    return el;
}

void hv_pstate_set(HvCpu *cpu, uint64_t spsr) {
    cpu->nzcv = spsr & 0xf0000000;
    cpu->daif = spsr & HV_PSTATE_DAIF;
    set_extra(cpu, spsr & PSTATE_EXTRA_MASK);
    hv_sp_switch(cpu, return_el(spsr), spsr & 1);
}

void hv_take_exception(HvCpu *cpu, int type, uint32_t esr, uint64_t far, int set_far, uint64_t ret) {
    HvStats *st = hv_run_stats(cpu);
    if (type == HV_EXC_SYNC) {
        uint64_t count = __atomic_load_n(&st->exceptions, __ATOMIC_RELAXED);
        __atomic_store_n(&st->exceptions, count + 1, __ATOMIC_RELAXED);
    } else {
        uint64_t count = __atomic_load_n(&st->interrupts, __ATOMIC_RELAXED);
        __atomic_store_n(&st->interrupts, count + 1, __ATOMIC_RELAXED);
    }
    uint64_t spsr = hv_pstate_get(cpu);
    {
        uint32_t k = st->nelchg++ & 15;
        st->elchg[k].from = ret, st->elchg[k].spsr = spsr, st->elchg[k].kind = (uint32_t)type, st->elchg[k].el = cpu->el;
        st->elchg[k].to = esr;
    }
    if (cpu->m->trace || cpu->m->log >= 2)
        fprintf(stderr, "exception type %d esr %08x far %llx from pc %llx el%u\n", type, esr, (unsigned long long)far,
                (unsigned long long)ret, cpu->el);
    if (type == HV_EXC_SYNC && cpu->m->log >= 2) {
        uint64_t pa;
        uint32_t instruction = 0;
        if (!hv_mmu_access(cpu, ret, HV_ACC_EXEC, cpu->el, &pa))
            hv_phys_read(cpu->m, pa, &instruction, sizeof instruction);
        fprintf(stderr, "  instruction %08x sp %llx sctlr %llx ttbr0 %llx tcr %llx\n", instruction,
            (unsigned long long)cpu->sp, (unsigned long long)cpu->sctlr_el1,
            (unsigned long long)cpu->ttbr0_el1, (unsigned long long)cpu->tcr_el1);
        for (int index = 0; index < 31; index++)
            fprintf(stderr, " x%d=%llx%s", index, (unsigned long long)cpu->x[index], index % 4 == 3 ? "\n" : "");
        fprintf(stderr, "\n");
    }
    uint64_t offset = cpu->el == 0 ? 0x400 : cpu->spsel ? 0x200 : 0x000;
    cpu->spsr_el1 = spsr;
    cpu->elr_el1 = ret;
    if (type == HV_EXC_SYNC || type == HV_EXC_SERROR) cpu->esr_el1 = esr;
    if (set_far) cpu->far_el1 = far;
    hv_sp_switch(cpu, 1, 1);
    cpu->daif = HV_PSTATE_DAIF;
    uint64_t extra = cpu->pstate_extra;
    if (!((cpu->sctlr_el1 >> 23) & 1)) extra |= HV_PSTATE_PAN; /* SCTLR_EL1.SPAN == 0 */
    extra &= ~(1ull << 12);
    if ((cpu->sctlr_el1 >> 44) & 1) extra |= 1ull << 12;      /* SSBS from DSSBS */
    set_extra(cpu, extra);
    cpu->excl_addr = ~0ull;
    cpu->pc = (cpu->vbar_el1 & ~0x7ffull) + offset + (uint64_t)type * 0x80;
    cpu->exit_reason = HV_EXIT_EXCEPTION;
}

void hv_raise_sync(HvCpu *cpu, uint32_t ec, uint32_t iss, uint64_t far, uint64_t pc) {
    int set_far = ec == HV_EC_PC_ALIGN || ec == HV_EC_IABT_LOWER || ec == HV_EC_IABT_SAME ||
                  ec == HV_EC_DABT_LOWER || ec == HV_EC_DABT_SAME;
    hv_take_exception(cpu, HV_EXC_SYNC, ec << 26 | 1u << 25 | (iss & 0x1ffffff), far, set_far, pc);
}

void hv_raise_undef(HvCpu *cpu, uint64_t pc) {
    static int reported;
    if (cpu->el == 0 && ((pc >> 55) & 1) && reported++ < 3) hv_debug_el0_in_kernel(cpu, "undef");
    if (cpu->m->log) {
        uint32_t insn = 0;
        uint64_t pa;
        if (!hv_mmu_access(cpu, pc, HV_ACC_EXEC, cpu->el, &pa)) hv_phys_read(cpu->m, pa, &insn, 4);
        fprintf(stderr, "undefined: pc %llx insn %08x el%u\n", (unsigned long long)pc, insn, cpu->el);
        if (cpu->el == 1) { /* a kernel assert: its backtrace, from the frame pointers (lr first) */
            fprintf(stderr, "  backtrace: lr %llx", (unsigned long long)(cpu->x[30] | 0xffffff8000000000ull));
            uint64_t fp = cpu->x[29];
            for (int i = 0; i < 24 && fp; i++) {
                uint64_t fr[2], fpa;
                if (hv_mmu_access(cpu, fp, HV_ACC_READ, 1, &fpa) || hv_phys_read(cpu->m, fpa, fr, 16)) break;
                uint64_t ret = fr[1] | 0xffffff8000000000ull; /* strip the PAC bits */
                fprintf(stderr, " %llx", (unsigned long long)ret);
                if (fr[0] <= fp) break;
                fp = fr[0];
            }
            fprintf(stderr, "\n  vbar %llx\n", (unsigned long long)cpu->vbar_el1);
        }
    }
    hv_raise_sync(cpu, HV_EC_UNKNOWN, 0, 0, pc);
}

void hv_raise_abort(HvCpu *cpu, int insn, uint64_t va, uint32_t fsc, int wnr, int s1ptw, uint64_t pc) {
    uint32_t ec = insn ? (cpu->el ? HV_EC_IABT_SAME : HV_EC_IABT_LOWER)
                       : (cpu->el ? HV_EC_DABT_SAME : HV_EC_DABT_LOWER);
    uint32_t iss = fsc | (uint32_t)(wnr && !insn) << 6 | (uint32_t)s1ptw << 7;
    hv_raise_sync(cpu, ec, iss, va, pc);
}

void hv_eret(HvCpu *cpu) {
    if (cpu->m) {
        HvStats *st = hv_run_stats(cpu);
        uint32_t k = st->nelchg++ & 15;
        st->elchg[k].from = cpu->pc, st->elchg[k].to = cpu->elr_el1, st->elchg[k].spsr = cpu->spsr_el1;
        st->elchg[k].kind = 9, st->elchg[k].el = cpu->el;
    }
    cpu->pc = cpu->elr_el1;
    hv_pstate_set(cpu, cpu->spsr_el1);
    cpu->excl_addr = ~0ull;
}

static void *resume_refused(HvCpu *cpu, unsigned reason, int saved) {
    /* A light miss retries the full helper, which records the refusal once. */
    if (!saved) return NULL;
    if (cpu->m->stats_interval && reason < 5) cpu->m->stats.fr_fail[reason]++;
    if (cpu->pc_state) {
        uint64_t *counter = &cpu->pc_state->perf.resume_fail[reason];
        __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

/* Shared by the full helper and its preflight with SIMD still live. Only the
   saved path may initialize libc settings or resolve/reset an IJC filter. */
static void *resume_target(HvCpu *cpu, uint64_t va, uint32_t flags, uint64_t daif, int saved) {
    static int off = -1; /* HV_NO_FAST_RESUME */
    int disabled = __atomic_load_n(&off, __ATOMIC_RELAXED);
    if (disabled < 0) {
        if (!saved) return NULL;
        disabled = getenv("HV_NO_FAST_RESUME") != NULL;
        __atomic_store_n(&off, disabled, __ATOMIC_RELAXED);
    }
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (disabled || !m->chain || m->trace || m->log >= 2 || !p ||
        va == m->stop_pc || va == m->stop_pc2 || cpu->halted || cpu->off)
        return resume_refused(cpu, 0, saved);
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED))
        return resume_refused(cpu, 1, saved);
    if ((p->irq_line && !(daif & HV_PSTATE_I)) || (p->fiq_line && !(daif & HV_PSTATE_F)))
        return resume_refused(cpu, 2, saved);
    if (cpu->timer_due) {
#ifdef __ANDROID__
        uint64_t now = saved ? hv_host_counter() : hv_android_counter_read(hv_android_counter_hz);
#else
        uint64_t now = hv_host_counter();
#endif
        if (now >= cpu->timer_due) return resume_refused(cpu, 3, saved);
    }
    int kernel = flags & HV_BLOCK_EL1;
    if ((int)((va >> 55) & 1) != kernel || (va & 3)) return resume_refused(cpu, 5, saved);
    uint64_t tag = va ^ cpu->ijc_salt[kernel];
    uint64_t *ent = p->ijc + (size_t)(flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8) + (size_t)hv_ijc_index(tag) * 2;
    void *code = ent[0] == tag ? (void *)(uintptr_t)ent[1] : ent[2] == tag ? (void *)(uintptr_t)ent[3] : NULL;
    if (!code && saved) {
        code = hv_ijc_resolve_saved(cpu, va, flags);
        if (code) __atomic_store_n(&p->perf.resume_resolved,
            __atomic_load_n(&p->perf.resume_resolved, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }
    if (!code) return resume_refused(cpu, 4, saved);
    if (m->stats_interval) m->stats.fast_resumes++;
    __atomic_store_n(&p->perf.fast_resumes,
        __atomic_load_n(&p->perf.fast_resumes, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    return code;
}

void *hv_exception_resume(HvCpu *cpu) {
    uint32_t flags = hv_block_state_flags(cpu, cpu->el, cpu->spsel, cpu->pstate_extra);
    void *code = resume_target(cpu, cpu->pc, flags, cpu->daif, 1);
    if (code) cpu->exit_reason = HV_EXIT_BRANCH;
    return code;
}

#ifdef __ANDROID__
/* Bind the library's thunk locally; native test executables still import it. */
__attribute__((visibility("protected")))
int hv_exception_light(HvCpu *cpu, const HvHelperInfo *info) {
    /* clock_gettime and logging may clobber live SIMD. The hardware-counter
       capability is initialized once before vCPUs start; zero keeps the full path. */
    uint64_t hz = hv_android_counter_hz;
    if (!hz || cpu->m->trace || cpu->m->log >= 2) return 0;
    unsigned op = info->op & 15, el, spsel;
    uint64_t va, extra, daif;
    if (op == HV_OP_ERET) {
        uint64_t spsr = cpu->spsr_el1;
        el = return_el(spsr);
        spsel = el ? spsr & 1 : 0;
        extra = spsr & PSTATE_EXTRA_MASK;
        daif = spsr & HV_PSTATE_DAIF;
        va = cpu->elr_el1;
    } else if (op == HV_OP_EXCEPTION && (info->insn & 0xffe0001f) == 0xd4000001) {
        uint64_t offset = cpu->el == 0 ? 0x400 : cpu->spsel ? 0x200 : 0;
        va = (cpu->vbar_el1 & ~0x7ffull) + offset;
        el = spsel = 1;
        extra = cpu->pstate_extra;
        if (!((cpu->sctlr_el1 >> 23) & 1)) extra |= HV_PSTATE_PAN;
        daif = HV_PSTATE_DAIF;
    } else return 0;
    uint64_t start = hv_android_counter_read(hz);
    void *code = resume_target(cpu, va, hv_block_state_flags(cpu, el, spsel, extra), daif, 0);
    if (!code) return 0; /* Still the original state: the full helper executes the instruction once. */
    if (op == HV_OP_ERET) hv_eret(cpu);
    else hv_take_exception(cpu, HV_EXC_SYNC,
        HV_EC_SVC64 << 26 | 1u << 25 | ((info->insn >> 5) & 0xffff), 0, 0, info->pc + 4);
    cpu->exit_reason = HV_EXIT_BRANCH;
    cpu->helper_ret = (uint64_t)(uintptr_t)code;
    HvPerCpu *p = cpu->pc_state;
    __atomic_store_n(&p->perf.light_resumes,
        __atomic_load_n(&p->perf.light_resumes, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&p->perf.helper_calls[op],
        __atomic_load_n(&p->perf.helper_calls[op], __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    if (cpu->m->stats_interval) cpu->m->stats.helper[op]++;
    __atomic_store_n(&p->perf.helper_ticks[op],
        __atomic_load_n(&p->perf.helper_ticks[op], __ATOMIC_RELAXED) + hv_android_counter_read(hz) - start, __ATOMIC_RELAXED);
    return 1;
}
#endif

static HvCpu *cpu_by_mpidr(HvMachine *m, uint64_t mpidr) {
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && (m->cpus[i]->mpidr & 0xff00ffffffull) == (mpidr & 0xff00ffffffull)) return m->cpus[i];
    return NULL;
}

/* PSCI 1.0. */
static uint64_t psci(HvCpu *cpu, uint64_t fn) {
    static int log = -1;
    if (log < 0) log = getenv("HV_PSCI_LOG") != NULL;
    if (log && ((uint32_t)fn >> 24 == 0x84 || (uint32_t)fn >> 24 == 0xc4))
        fprintf(stderr, "psci %#llx x1 %#llx x2 %#llx x3 %#llx pc %llx\n", (unsigned long long)fn, (unsigned long long)cpu->x[1],
                (unsigned long long)cpu->x[2], (unsigned long long)cpu->x[3], (unsigned long long)cpu->pc);
    switch ((uint32_t)fn) {
    case 0x84000000: return 0x10000;                         /* PSCI_VERSION: 1.0 */
    case 0x84000006: return 2;                               /* MIGRATE_INFO_TYPE: no trusted OS */
    case 0x84000008:                                         /* SYSTEM_OFF */
    case 0x84000009:                                         /* SYSTEM_RESET */
        for (int i = 0; i < cpu->m->ncpus; i++) /* the whole machine stops */
            if (cpu->m->cpus[i]) cpu->m->cpus[i]->halted = (uint32_t)fn == 0x84000008 ? 1 : 2;
        hv_machine_kick_all(cpu->m);
        return 0;
    case 0x8400000a: {                                       /* PSCI_FEATURES */
        uint32_t q = (uint32_t)cpu->x[1];
        if (q == 0x84000000 || q == 0x84000002 || q == 0x84000006 || q == 0x84000008 || q == 0x84000009 ||
            q == 0x8400000a || q == 0xc4000003 || q == 0x84000003 || q == 0xc4000004 || q == 0x84000004)
            return 0;
        return (uint64_t)-1;
    }
    case 0x84000002:                                         /* CPU_OFF: until another CPU_ON */
        cpu->off = 1;
        return 0;
    case 0x84000003: case 0xc4000003: {                      /* CPU_ON: target, entry point, context id */
        HvCpu *t = cpu_by_mpidr(cpu->m, cpu->x[1]);
        if (!t) return (uint64_t)-2;                         /* INVALID_PARAMETERS */
        if (!t->off) return (uint64_t)-4;                    /* ALREADY_ON */
        while (!__atomic_load_n(&t->parked_off, __ATOMIC_SEQ_CST)) sched_yield(); /* still on its way out of CPU_OFF */
        uint64_t mpidr = t->mpidr, entry = cpu->x[2], context = cpu->x[3];
        if ((uint32_t)fn == 0x84000003) entry = (uint32_t)entry, context = (uint32_t)context;
        /* As at reset: EL1h, MMU and caches off, everything masked. Its thread
           waits on wake_mu, so it cannot see the CPU half reset. */
        pthread_mutex_lock(&t->pc_state->wake_mu);
        HvPerCpu *pcs = t->pc_state;
        hv_cpu_reset_index(t, cpu->m, t->index);
        t->mpidr = mpidr;
        t->pc = entry;
        t->x[0] = context;
        t->parked_off = 1;
        __atomic_store_n(&t->off, 0, __ATOMIC_RELEASE);
        pcs->wake_pending = 1;
        pthread_cond_signal(&pcs->wake_cv);
        pthread_mutex_unlock(&pcs->wake_mu);
        return 0;
    }
    case 0x84000004: case 0xc4000004: {                      /* AFFINITY_INFO: 0 on, 1 off */
        HvCpu *t = cpu_by_mpidr(cpu->m, cpu->x[1]);
        if (!t) return (uint64_t)-2;
        return t->off ? 1 : 0;
    }
    /* vmapple's paravirtualized PAC (XNU osfmk/arm64/hv_hvc.h): the guest
       cannot program PAC keys itself, so the hypervisor does. HengeVM never
       signs pointers, so there is nothing to program; each call only has to
       succeed (XNU spins on a nonzero x0). */
    case 0xc1000000: /* VMAPPLE_PAC_SET_INITIAL_STATE */
    case 0xc1000002: /* VMAPPLE_PAC_SET_A_KEYS */
    case 0xc1000003: /* VMAPPLE_PAC_SET_B_KEYS */
    case 0xc1000004: /* VMAPPLE_PAC_SET_EL0_DIVERSIFIER */
    case 0xc1000005: /* VMAPPLE_PAC_SET_EL0_DIVERSIFIER_AT_EL1 */
    case 0xc1000006: /* VMAPPLE_PAC_SET_G_KEY */
    case 0xc10000f0: /* VMAPPLE_PAC_NOP */
        return 0;
    case 0xc1000001: /* VMAPPLE_PAC_GET_DEFAULT_KEYS: x2 = default ROP id, x3 = default JOP id */
        cpu->x[2] = 0x524f50; /* the values only name keys, and no key is ever used */
        cpu->x[3] = 0x4a4f50;
        return 0;
    default:
        if (cpu->m->log) fprintf(stderr, "hengevm: unknown hypervisor call %#llx (x1 %#llx) at el%u\n",
                                 (unsigned long long)fn, (unsigned long long)cpu->x[1], cpu->el);
        return (uint64_t)-1;                                 /* NOT_SUPPORTED */
    }
}

/* Bring-up aid: x0-x3, and any string they point to (read with the current EL's mapping). */
void hv_debug_args(HvCpu *cpu) {
    for (int i = 0; i < 4; i++) fprintf(stderr, " x%d=%llx", i, (unsigned long long)cpu->x[i]);
    fprintf(stderr, "\n");
    for (int i = 0; i < 4; i++) {
        char str[161];
        int n = 0;
        for (; n < 160; n++) {
            uint64_t pa;
            if (hv_mmu_access(cpu, cpu->x[i] + n, HV_ACC_READ, cpu->el, &pa) || hv_phys_read(cpu->m, pa, &str[n], 1) ||
                str[n] < 9 || (unsigned char)str[n] > 126)
                break;
        }
        str[n] = 0;
        if (n >= 4) fprintf(stderr, "    x%d -> \"%s\"\n", i, str);
    }
}

int hv_exception_insn(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t imm16 = (insn >> 5) & 0xffff;
    uint32_t opc = (insn >> 21) & 7, ll = insn & 3;
    if (opc == 0 && ll == 1 && cpu->m->log >= 3) {
        fprintf(stderr, "svc #%x at %llx el%u:", imm16, (unsigned long long)pc, cpu->el);
        hv_debug_args(cpu);
    }
    if (opc == 0 && ll == 1) { /* SVC: ELR is the next instruction */
        hv_take_exception(cpu, HV_EXC_SYNC, HV_EC_SVC64 << 26 | 1u << 25 | imm16, 0, 0, pc + 4);
        return 1;
    }
    if (opc == 0 && ll == 2 && cpu->el == 1) { /* HVC: the hypervisor's PSCI and vmapple's PAC calls */
        cpu->x[0] = psci(cpu, cpu->x[0]);
        if (!cpu->halted && !cpu->off) return 0; /* like a call: the block carries on (xnu makes one per context switch) */
        cpu->pc = pc + 4;
        cpu->exit_reason = cpu->halted ? HV_EXIT_HALT : HV_EXIT_BRANCH; /* CPU_OFF: the dispatcher parks it */
        return 1;
    }
    if (opc == 0 && ll == 3 && !imm16 && cpu->el == 1 && cpu->m->smc_stub) {
        cpu->x[0] = UINT64_MAX;
        return 0;
    }
    if (opc == 1 && ll == 0) { /* BRK */
        hv_take_exception(cpu, HV_EXC_SYNC, HV_EC_BRK << 26 | 1u << 25 | imm16, 0, 0, pc);
        return 1;
    }
    /* SMC with no EL3, HVC from EL0, HLT without halting debug, DCPS: undefined. */
    hv_raise_undef(cpu, pc);
    return 1;
}

int hv_check_interrupts(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    (void)m;
    if (p->fiq_line && !(cpu->daif & HV_PSTATE_F)) {
        hv_take_exception(cpu, HV_EXC_FIQ, 0, 0, 0, cpu->pc);
        return 1;
    }
    if (p->irq_line && !(cpu->daif & HV_PSTATE_I)) {
        hv_take_exception(cpu, HV_EXC_IRQ, 0, 0, 0, cpu->pc);
        return 1;
    }
    return 0;
}
