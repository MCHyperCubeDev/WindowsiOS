#include "jit_region.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#else
#include <fcntl.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* The split shape on a host that can make it itself: plain RW memory, an
   alias, and the original turned R-X. Works for macOS binaries without the
   hardened runtime; on iOS the executable half has to come from a debugger. */
static int open_split(HvJitRegion *region, size_t bytes) {
#if defined(__ANDROID__)
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || !bytes || bytes > SIZE_MAX - (size_t)page_size) return -1;
    bytes = (bytes + (size_t)page_size - 1) & ~((size_t)page_size - 1);
    int fd = (int)syscall(__NR_memfd_create, "windowsios-jit", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)bytes) != 0) {
        close(fd);
        return -1;
    }
    void *rx = mmap(NULL, bytes, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    void *rw = rx == MAP_FAILED ? MAP_FAILED : mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (rx == MAP_FAILED || rw == MAP_FAILED) {
        if (rx != MAP_FAILED) munmap(rx, bytes);
        return -1;
    }
    if (hv_jit_region_attach(region, rx, rw, bytes) != 0) {
        munmap(rw, bytes);
        munmap(rx, bytes);
        return -1;
    }
#else
    void *rx = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) return -1;
    vm_address_t rw = 0;
    vm_prot_t cur, max;
    if (vm_remap(mach_task_self(), &rw, bytes, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)rx, FALSE, &cur, &max,
                 VM_INHERIT_NONE) != KERN_SUCCESS ||
        mprotect(rx, bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(rx, bytes);
        return -1;
    }
    if (hv_jit_region_attach(region, rx, (void *)rw, bytes) != 0) return -1;
#endif
    region->owned = 1;
    return 0;
}

int hv_jit_region_open(HvJitRegion *region, size_t bytes) {
    memset(region, 0, sizeof *region);
    if (getenv("HV_JIT_SPLIT")) return open_split(region, bytes);
#if TARGET_OS_OSX
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return -1;
    region->base = p;
    region->capacity = bytes / sizeof(uint32_t);
    region->owned = 1;
    return 0;
#else
    return open_split(region, bytes); /* works only where nothing enforces code signing (tests on a jailbroken device) */
#endif
}

int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes) {
    memset(region, 0, sizeof *region);
    if (!rx || !rw || bytes < 4096) return -1;
    region->base = rx;
    region->rw_diff = (intptr_t)((uint8_t *)rw - (uint8_t *)rx);
    region->capacity = bytes / sizeof(uint32_t);
    return 0;
}

void hv_jit_region_close(HvJitRegion *region) {
    if (region->owned && region->base) {
        size_t bytes = region->capacity * sizeof(uint32_t);
        if (region->rw_diff) munmap((uint8_t *)region->base + region->rw_diff, bytes);
        munmap(region->base, bytes);
    }
    memset(region, 0, sizeof *region);
}

void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *src, size_t bytes) {
    /* One instruction may be rewritten while other CPUs run it (chaining a branch).
       memcpy may copy a word in pieces, and a CPU fetching in between takes half of
       the old branch and half of the new one: a jump to nowhere. */
    if (bytes == 4) {
        uint32_t word;
        memcpy(&word, src, 4);
#if TARGET_OS_OSX
        if (!region->rw_diff) pthread_jit_write_protect_np(0);
#endif
        __atomic_store_n((uint32_t *)((uint8_t *)start + region->rw_diff), word, __ATOMIC_RELEASE);
        return;
    }
    if (region->rw_diff) {
        memcpy((uint8_t *)start + region->rw_diff, src, bytes);
        return;
    }
#if TARGET_OS_OSX
    pthread_jit_write_protect_np(0); /* MAP_JIT: writable on this thread only, until hv_jit_finish */
#endif
    memcpy(start, src, bytes);
}

#if defined(__ANDROID__)
static inline void sync_cache_lines(uintptr_t start, size_t words, uintptr_t line, int instruction) {
    if (!words) return;
    uintptr_t end = start + words * sizeof(uint32_t);
    for (uintptr_t p = start & ~(line - 1); p < end; p += line) {
        if (instruction) __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
        else __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
    }
}
#endif

void hv_jit_finish_block(HvJitRegion *region, uint32_t *hot, size_t hot_words,
                         uint32_t *cold, size_t cold_words) {
#if defined(__ANDROID__)
    if (!hot_words && !cold_words) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    /* Clean the aliases used for writes before invalidating the ones used to fetch. */
    if (!(ctr & (1ull << 28))) { /* IDC */
        uintptr_t line = 4u << ((ctr >> 16) & 15);
        sync_cache_lines((uintptr_t)hot + region->rw_diff, hot_words, line, 0);
        sync_cache_lines((uintptr_t)cold + region->rw_diff, cold_words, line, 0);
    }
    __asm__ volatile("dsb ish" ::: "memory");
    if (!(ctr & (1ull << 29))) { /* DIC */
        uintptr_t line = 4u << (ctr & 15);
        sync_cache_lines((uintptr_t)hot, hot_words, line, 1);
        sync_cache_lines((uintptr_t)cold, cold_words, line, 1);
        __asm__ volatile("dsb ish" ::: "memory");
    }
    __asm__ volatile("isb" ::: "memory");
#else
    (void)region;
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
    if (cold_words) sys_icache_invalidate(cold, cold_words * sizeof(uint32_t));
    if (hot_words) sys_icache_invalidate(hot, hot_words * sizeof(uint32_t));
#endif
}

void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words) {
    hv_jit_finish_block(region, start, start ? words : 0, NULL, 0);
}

/* Any thread: an even number of words (blocks stay 8-byte aligned), taken atomically. */
uint32_t *hv_jit_reserve(HvJitRegion *region, size_t words) {
    return hv_jit_reserve_up_to(region, words, &words);
}

uint32_t *hv_jit_reserve_up_to(HvJitRegion *region, size_t minimum, size_t *words) {
    size_t cap = region->limit && region->limit < region->capacity ? region->limit : region->capacity;
    cap &= ~(size_t)1;
    if (minimum > cap || minimum > *words) return NULL;
    minimum = (minimum + 1) & ~(size_t)1;
    size_t want = *words < cap ? (*words + 1) & ~(size_t)1 : cap;
    size_t at = __atomic_load_n(&region->used, __ATOMIC_RELAXED);
    for (;;) {
        if (at > cap || minimum > cap - at) return NULL;
        size_t take = want < cap - at ? want : cap - at;
        if (__atomic_compare_exchange_n(&region->used, &at, at + take, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            *words = take;
            return region->base + at;
        }
    }
}

void hv_jit_reset(HvJitRegion *region) {
    region->used = 0;
}
