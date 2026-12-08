#ifndef WINDOWS_ANDROID_MEMORY_H
#define WINDOWS_ANDROID_MEMORY_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

#define HV_ANDROID_JIT_MIN_BYTES ((size_t)256 << 20)
#define HV_ANDROID_JIT_DEFAULT_BYTES ((size_t)512 << 20)
#define HV_ANDROID_JIT_MAX_BYTES ((size_t)2048 << 20)

typedef struct AndroidMemoryPlan {
    uint64_t ram_bytes;
    size_t jit_bytes;
} AndroidMemoryPlan;

int hv_android_memory_info(uint64_t *total, uint64_t *available);
uint64_t hv_android_jit_budget(size_t jit_bytes);
int hv_android_jit_size(uint64_t requested_mb, size_t *bytes);
int hv_android_memory_plan(uint64_t total, uint64_t available, uint64_t requested_mb, AndroidMemoryPlan *plan);
void *hv_android_ram_open(size_t bytes);
int hv_android_ram_prefault(void *ram, size_t bytes, const _Atomic int *cancelled);

#endif
