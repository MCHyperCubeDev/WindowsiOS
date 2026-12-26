#ifndef HV_JIT_PROFILE_H
#define HV_JIT_PROFILE_H

#include <stdint.h>

enum { HV_JIT_PROFILE_SLOTS = 16384, HV_JIT_PROFILE_STRIDE = 64 };

typedef struct HvJitProfile {
    struct {
        uint64_t va, pa, digest;
        uint32_t flags, insns, generation;
    } entries[HV_JIT_PROFILE_SLOTS];
    uint64_t sampled, repeats, after_flush, changed, collisions;
    uint64_t compile_ticks, repeat_ticks, after_flush_ticks, overhead_ticks;
} HvJitProfile;

static inline uint64_t hv_jit_profile_key(uint64_t va, uint64_t pa, uint32_t flags) {
    uint64_t key = (va >> 2) ^ pa * 0xc2b2ae3d27d4eb4full ^ (uint64_t)flags * 0x9e3779b97f4a7c15ull;
    key ^= key >> 30;
    key *= 0xbf58476d1ce4e5b9ull;
    return key ^ (key >> 27);
}

/* Caller holds tr_mu. Bounded, deterministic 1/64 sampling; slot eviction undercounts reuse. */
static inline void hv_jit_profile_note(HvJitProfile *p, uint64_t key, uint64_t va, uint64_t pa,
        uint32_t flags, uint32_t generation, const uint32_t *code, uint32_t insns, uint64_t ticks) {
    if (!p || (key & (HV_JIT_PROFILE_STRIDE - 1))) return;
    uint64_t digest = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < insns; i++) digest = (digest ^ code[i]) * 0x100000001b3ull;
    unsigned slot = (unsigned)(key >> 6) & (HV_JIT_PROFILE_SLOTS - 1);
    __typeof__(p->entries[0]) *entry = &p->entries[slot];
    p->sampled++;
    p->compile_ticks += ticks;
    if (entry->insns && entry->va == va && entry->pa == pa && entry->flags == flags) {
        if (entry->insns == insns && entry->digest == digest) {
            p->repeats++;
            p->repeat_ticks += ticks;
            if (entry->generation != generation) {
                p->after_flush++;
                p->after_flush_ticks += ticks;
            }
        } else p->changed++;
    } else if (entry->insns) p->collisions++;
    *entry = (__typeof__(*entry)){va, pa, digest, flags, insns, generation};
}

#endif
