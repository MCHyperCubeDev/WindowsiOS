#ifndef HV_PLATFORM_H
#define HV_PLATFORM_H

#include <stdint.h>
#include <pthread.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <immintrin.h>
#ifdef far
#undef far
#endif
#ifdef near
#undef near
#endif

static inline uint64_t hv_host_counter(void) {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    uint64_t ticks = (uint64_t)now.QuadPart, hz = (uint64_t)frequency.QuadPart;
    return ticks / hz * 24000000ull + ticks % hz * 24000000ull / hz;
}

static inline int hv_host_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex, uint64_t ticks) {
    struct timespec timeout;
    clock_gettime(CLOCK_REALTIME, &timeout);
    timeout.tv_sec += (time_t)(ticks / 24000000ull);
    timeout.tv_nsec += (long)(ticks % 24000000ull) * 1000 / 24;
    if (timeout.tv_nsec >= 1000000000) {
        timeout.tv_sec++;
        timeout.tv_nsec -= 1000000000;
    }
    return pthread_cond_timedwait(cond, mutex, &timeout);
}
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach_time.h>

static inline uint64_t hv_host_counter(void) {
    return mach_absolute_time();
}

static inline int hv_host_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex, uint64_t ticks) {
    struct timespec timeout = {(time_t)(ticks / 24000000), (long)(ticks % 24000000) * 1000 / 24};
    return pthread_cond_timedwait_relative_np(cond, mutex, &timeout);
}
#else
#if defined(__ANDROID__)
#include "android_cpu.h"

/* Requires the initialized 19.2/24 MHz capability; no libc with live guest SIMD. */
static inline uint64_t hv_android_counter_read(uint64_t hz) {
    uint64_t ticks;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
    return hz == 19200000 ? ticks + (ticks >> 2) : ticks;
}
#endif

static inline uint64_t hv_host_counter(void) {
#if defined(__ANDROID__)
    if (hv_android_counter_hz) {
        return hv_android_counter_read(hv_android_counter_hz);
    }
#endif
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 24000000ull + (uint64_t)now.tv_nsec * 3 / 125;
}

static inline int hv_host_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex, uint64_t ticks) {
    struct timespec timeout;
    clock_gettime(CLOCK_MONOTONIC, &timeout);
    timeout.tv_sec += (time_t)(ticks / 24000000);
    timeout.tv_nsec += (long)(ticks % 24000000) * 1000 / 24;
    if (timeout.tv_nsec >= 1000000000) {
        timeout.tv_sec++;
        timeout.tv_nsec -= 1000000000;
    }
    return pthread_cond_timedwait_monotonic_np(cond, mutex, &timeout);
}
#endif

static inline void hv_host_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64)
    __asm__ volatile("pause" ::: "memory");
#endif
}

static inline void hv_host_event(void) {
#if defined(__aarch64__)
    __asm__ volatile("sev" ::: "memory");
#endif
}

#endif
