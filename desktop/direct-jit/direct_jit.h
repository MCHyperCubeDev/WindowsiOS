#ifndef HV_DIRECT_X64_JIT_H
#define HV_DIRECT_X64_JIT_H
#include "cpu.h"

enum HvX64Exit { HV_X64_NEXT, HV_X64_BRANCH, HV_X64_UNSUPPORTED };
typedef uint32_t (*HvX64Entry)(HvCpu *);
typedef struct HvX64Block {
    HvX64Entry entry;
    void *allocation;
    size_t host_bytes;
    uint32_t guest_insns, unsupported_insn;
} HvX64Block;

/* The caller owns instruction fetch, mapping identity and invalidation.
 * No IR, interpreter or external translation engine participates here.
 * block must be empty or released before compiling into it again. */
int hv_x64_compile(HvX64Block *block, uint64_t pc, const uint32_t *code, size_t count);
void hv_x64_release(HvX64Block *block);

typedef struct HvX64Engine HvX64Engine;
typedef size_t (*HvX64Fetch)(void *opaque, uint64_t pc, uint32_t *words, size_t capacity);
typedef struct HvX64Stats {
    uint64_t blocks, translations, edge_hits, cache_hits, host_bytes;
} HvX64Stats;
enum HvX64RunExit { HV_X64_RUN_BUDGET, HV_X64_RUN_REQUEST, HV_X64_RUN_FETCH, HV_X64_RUN_UNSUPPORTED };
/* One engine per vCPU. context identifies the current instruction address space.
 * Invalidate on code writes/remaps, with this vCPU stopped. */
HvX64Engine *hv_x64_engine_create(size_t slots);
void hv_x64_engine_destroy(HvX64Engine *engine);
void hv_x64_engine_invalidate(HvX64Engine *engine);
enum HvX64RunExit hv_x64_engine_run(HvX64Engine *engine, HvCpu *cpu, uint64_t context,
    HvX64Fetch fetch, void *opaque, uint64_t block_budget);
HvX64Stats hv_x64_engine_stats(const HvX64Engine *engine);
#endif
