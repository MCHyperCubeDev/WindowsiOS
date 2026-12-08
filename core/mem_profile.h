#ifndef HV_MEM_PROFILE_H
#define HV_MEM_PROFILE_H

#include <stdint.h>
#include "refill.h"

/* Low four op bits select the helper; bits 7:4 describe a memory fallback.
   Higher bits use refill.h's shared assembly ABI. */
enum {
    HV_MEM_ORIGIN_UNKNOWN, HV_MEM_ORIGIN_GUARD, HV_MEM_ORIGIN_WRITEBACK,
    HV_MEM_ORIGIN_VECTOR, HV_MEM_ORIGIN_CASP, HV_MEM_ORIGIN_EXCLUSIVE,
    HV_MEM_ORIGIN_GROUP, HV_MEM_ORIGIN_FORCED, HV_MEM_ORIGIN_REFILL,
    HV_MEM_ORIGIN_COUNT
};
#define HV_MEM_TAG(reason) (1u | (uint32_t)(reason) << 4)
enum { HV_REFILL_CROSS, HV_REFILL_ALIGN, HV_REFILL_TAIL, HV_REFILL_RETRY,
       HV_REFILL_FAULT, HV_REFILL_TAG, HV_REFILL_REASON_COUNT };
enum { HV_MEM_PATH_RAM = 1, HV_MEM_PATH_MMIO = 2, HV_MEM_PATH_ABORT = 4,
       HV_MEM_PATH_CODE = 8, HV_MEM_PATH_CROSS = 16, HV_MEM_PATH_ALIGN = 32,
       HV_MEM_PATH_ROM = 64, HV_MEM_PATH_COUNT = 7 };
enum { HV_MEM_PROFILE_STRIDE = 2048, HV_MEM_PROFILE_KINDS = 12, HV_MEM_PROFILE_HOT = 128 };

typedef struct HvMemBucket { uint64_t count, ticks; } HvMemBucket;
typedef struct HvMemHot {
    uint64_t pc, context, count, ticks, max_ticks;
    uint32_t insn, origin, kind, level;
} HvMemHot;
typedef struct HvMemProfile {
    uint32_t lock, capturing, path_flags; /* capturing/path_flags belong only to the vCPU. */
    uint64_t dropped;
    HvMemBucket total, origin[HV_MEM_ORIGIN_COUNT], kind[HV_MEM_PROFILE_KINDS], path[HV_MEM_PATH_COUNT];
    uint64_t max_ticks, replacements;
    HvMemHot hot[HV_MEM_PROFILE_HOT];
} HvMemProfile;

static inline int hv_mem_profile_pick(uint64_t sequence, unsigned cpu) {
    /* Multiplicative selection avoids always sampling the same phase of a 2048-call loop. */
    return ((sequence + cpu * 977ull) * 0x9e3779b97f4a7c15ull >> 53) == 0;
}
static inline int hv_mem_profile_lock(HvMemProfile *p) {
    return !__atomic_exchange_n(&p->lock, 1, __ATOMIC_ACQUIRE);
}
static inline void hv_mem_profile_unlock(HvMemProfile *p) {
    __atomic_store_n(&p->lock, 0, __ATOMIC_RELEASE);
}
struct HvCpu;
uint32_t hv_mem_profile_run(struct HvCpu *cpu, uint32_t insn, uint64_t pc, unsigned origin);

#endif
