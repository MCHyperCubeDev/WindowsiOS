#ifdef __ANDROID__
#include "mem_profile.h"
#include "machine.h"
#include "memop.h"
#include "platform.h"

uint32_t hv_mem_profile_run(HvCpu *cpu, uint32_t insn, uint64_t pc, unsigned origin) {
    HvMemProfile *p = &cpu->pc_state->mem_profile;
    uint64_t sequence = __atomic_load_n(&cpu->pc_state->perf.helper_calls[1], __ATOMIC_RELAXED);
    if (p->capturing || !hv_mem_profile_pick(sequence, cpu->index)) return hv_mem_emulate(cpu, insn, pc);
    HvMemOp op;
    unsigned kind = HV_MEM_PROFILE_KINDS - 1, path = 0, level = cpu->el;
    uint64_t context = level ? cpu->ttbr1_el1 : cpu->ttbr0_el1;
    if (!hv_mem_decode(insn, &op)) {
        kind = (unsigned)op.kind;
        uint64_t va = op.mode == HV_ADDR_LITERAL ? pc : op.rn == 31 ? cpu->sp : cpu->x[op.rn];
        if (op.mode == HV_ADDR_OFFSET || op.mode == HV_ADDR_PRE || op.mode == HV_ADDR_LITERAL) va += op.imm;
        if (op.mode == HV_ADDR_REG) {
            uint64_t offset = op.rm == 31 ? 0 : cpu->x[op.rm];
            if (op.ext == 2) offset = (uint32_t)offset;
            if (op.ext == 6) offset = (uint64_t)(int64_t)(int32_t)offset;
            va += offset << op.shift;
        }
        if ((va & 4095) + op.bytes > 4096) path |= HV_MEM_PATH_CROSS;
        if (op.align && (va & (op.bytes - 1))) path |= HV_MEM_PATH_ALIGN;
    }
    p->path_flags = path;
    p->capturing = 1;
    uint64_t start = hv_host_counter();
    uint32_t result = hv_mem_emulate(cpu, insn, pc);
    uint64_t ticks = hv_host_counter() - start;
    p->capturing = 0;
    path = p->path_flags | (result ? HV_MEM_PATH_ABORT : 0);
    if (!hv_mem_profile_lock(p)) {
        __atomic_fetch_add(&p->dropped, 1, __ATOMIC_RELAXED);
        return result;
    }
    if (origin >= HV_MEM_ORIGIN_COUNT) origin = HV_MEM_ORIGIN_UNKNOWN;
    if (kind >= HV_MEM_PROFILE_KINDS) kind = HV_MEM_PROFILE_KINDS - 1;
    p->total.count++; p->total.ticks += ticks;
    p->origin[origin].count++; p->origin[origin].ticks += ticks;
    p->kind[kind].count++; p->kind[kind].ticks += ticks;
    for (unsigned bit = 0; bit < HV_MEM_PATH_COUNT; bit++) if (path & (1u << bit)) {
        p->path[bit].count++; p->path[bit].ticks += ticks;
    }
    if (ticks > p->max_ticks) p->max_ticks = ticks;
    uint64_t hash = (pc >> 2) * 0x9e3779b97f4a7c15ull ^ context ^ (uint64_t)insn << 11 ^ origin;
    HvMemHot *hot = &p->hot[(hash ^ (hash >> 32)) & (HV_MEM_PROFILE_HOT - 1)];
    if (!hot->count || hot->pc != pc || hot->context != context || hot->insn != insn ||
            hot->origin != origin || hot->level != level) {
        if (hot->count) p->replacements++;
        *hot = (HvMemHot){.pc = pc, .context = context, .insn = insn,
            .origin = origin, .kind = kind, .level = level};
    }
    hot->count++; hot->ticks += ticks;
    if (ticks > hot->max_ticks) hot->max_ticks = ticks;
    hv_mem_profile_unlock(p);
    return result;
}
#endif
