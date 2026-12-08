#define _GNU_SOURCE
#include "android_cpu.h"

#include <android/log.h>
#include <asm/hwcap.h>
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/resource.h>
#include <pthread.h>

uint64_t hv_android_counter_hz;
static pthread_once_t counter_once = PTHREAD_ONCE_INIT;

struct HostCore {
    int index;
    unsigned capacity;
};

static void counter_init(void) {
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency == 19200000 || frequency == 24000000) hv_android_counter_hz = frequency;
    __android_log_print(ANDROID_LOG_INFO, "WindowsARM64",
        "Host counter: %llu Hz; guest 24 MHz %s", (unsigned long long)frequency,
        hv_android_counter_hz ? "native JIT fast path" : "clock_gettime fallback");
}

static int compare_host_cores(const void *left, const void *right) {
    const struct HostCore *a = left, *b = right;
    if (a->capacity != b->capacity) return a->capacity < b->capacity ? 1 : -1;
    return a->index - b->index;
}

/* Keeps vCPUs on the fastest cores. On a big.LITTLE SoC the little cores are left to the
   I/O workers and the UI: a vCPU running there is several times slower, and every flush,
   TLBI and publication waits for the slowest one, so one vCPU placed on a little core slows
   the whole guest. The old rule took the fastest `count` cores, which on an eight-core phone
   meant all of them — no restriction at all, and the little cores were fair game again.
   A device whose cores report the same capacity keeps all of them, so this only narrows the
   set where the kernel says the cores differ. */
void hv_android_prepare_cpu_thread(int count, unsigned cpu_index) {
    if (setpriority(PRIO_PROCESS, 0, -2) != 0)
        __android_log_print(ANDROID_LOG_WARN, "WindowsARM64",
            "vCPU %u priority boost unavailable: errno=%d", cpu_index, errno);
    if (count < 1 || count > CPU_SETSIZE || cpu_index >= (unsigned)count) return;

    cpu_set_t allowed, selected;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return;
    struct HostCore host_cores[CPU_SETSIZE];
    int host_core_count = 0;
    for (int index = 0; index < CPU_SETSIZE; index++) {
        if (!CPU_ISSET(index, &allowed)) continue;
        char path[128];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", index);
        FILE *input = fopen(path, "r");
        unsigned capacity = 0;
        if (input) {
            if (fscanf(input, "%u", &capacity) != 1) capacity = 0;
            fclose(input);
        }
        /* Android kernels may not expose capacity for every sibling. A bad
           entry must not disable affinity for all the cores that do work. */
        if (!capacity) continue;
        host_cores[host_core_count++] = (struct HostCore){.index = index, .capacity = capacity};
    }
    qsort(host_cores, host_core_count, sizeof host_cores[0], compare_host_cores);
    if (!host_core_count) {
        __android_log_print(ANDROID_LOG_WARN, "WindowsARM64",
            "vCPU affinity unavailable: no readable cpu_capacity entries");
        return;
    }

    /* Sorted fastest first: keep the cores within half of the fastest capacity, so the
       little cluster drops out where it exists and nothing drops out where it does not. */
    unsigned fastest = host_cores[0].capacity;
    int fast = 0;
    while (fast < host_core_count && host_cores[fast].capacity * 2 >= fastest) fast++;
    if (fast < 1) fast = 1;

    CPU_ZERO(&selected);
    for (int i = 0; i < fast; i++) CPU_SET(host_cores[i].index, &selected);
    if (sched_setaffinity(0, sizeof selected, &selected) == 0)
        __android_log_print(ANDROID_LOG_INFO, "WindowsARM64",
            "vCPU %u affinity: %d of %d cores (%u vCPUs share them)", cpu_index, fast,
            host_core_count, (unsigned)count);
    else
        __android_log_print(ANDROID_LOG_WARN, "WindowsARM64",
            "vCPU %u affinity failed: errno=%d", cpu_index, errno);
}

int hv_android_cpu_check(char *error, size_t capacity) {
    unsigned long required = HWCAP_FP | HWCAP_ASIMD | HWCAP_AES | HWCAP_PMULL |
        HWCAP_SHA1 | HWCAP_SHA2 | HWCAP_CRC32 | HWCAP_ATOMICS | HWCAP_FPHP |
        HWCAP_ASIMDHP | HWCAP_LRCPC;
    unsigned long missing = required & ~getauxval(AT_HWCAP);
    if (missing) {
        snprintf(error, capacity, "CPU 或系统内核缺少必要的 ARM64 特性（HWCAP 缺失 0x%lx）。", missing);
        return -1;
    }
    pthread_once(&counter_once, counter_init);
    return 0;
}

uint64_t hv_android_isar0(void) {
    unsigned long caps = getauxval(AT_HWCAP);
    uint64_t value = 0x0011100110212120ull;
    if (!(caps & HWCAP_SHA512)) value = (value & ~(15ull << 12)) | (1ull << 12);
    if (!(caps & HWCAP_ASIMDRDM)) value &= ~(15ull << 28);
    if (!(caps & HWCAP_SHA3)) value &= ~(15ull << 32);
    if (!(caps & HWCAP_ASIMDDP)) value &= ~(15ull << 44);
    if (!(caps & HWCAP_ASIMDFHM)) value &= ~(15ull << 48);
    if (!(caps & HWCAP_FLAGM)) value &= ~(15ull << 52);
    return value;
}

uint64_t hv_android_isar1(void) {
    unsigned long caps = getauxval(AT_HWCAP);
    unsigned long caps2 = getauxval(AT_HWCAP2);
    uint64_t value = 0x0000001100211001ull;
    if (!(caps & HWCAP_DCPOP)) value &= ~15ull;
    if (!(caps & HWCAP_JSCVT)) value &= ~(15ull << 12);
    if (!(caps & HWCAP_FCMA)) value &= ~(15ull << 16);
    if (!(caps & HWCAP_ILRCPC)) value = (value & ~(15ull << 20)) | (1ull << 20);
    if (!(caps2 & HWCAP2_FRINT)) value &= ~(15ull << 32);
    if (!(caps & HWCAP_SB)) value &= ~(15ull << 36);
    return value;
}
