#include "android_memory.h"
#include "machine.h"
#include "winvirt.h"

#include <errno.h>
#include <linux/memfd.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MIB (1024ull * 1024)

int hv_android_memory_info(uint64_t *total, uint64_t *available) {
    *total = *available = 0;
    FILE *input = fopen("/proc/meminfo", "r");
    if (!input) return -1;
    char line[256];
    while (fgets(line, sizeof line, input)) {
        unsigned long long kilobytes;
        if (sscanf(line, "MemTotal: %llu kB", &kilobytes) == 1) *total = kilobytes * 1024;
        if (sscanf(line, "MemAvailable: %llu kB", &kilobytes) == 1) *available = kilobytes * 1024;
    }
    fclose(input);
    if (!*total || !*available || *available > *total) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

uint64_t hv_android_jit_budget(size_t jit_bytes) {
    uint64_t blocks = jit_bytes / HV_BLOCK_BYTES_NOMINAL;
    return jit_bytes + blocks * (sizeof(HvBlock) + 2 * (sizeof(uint64_t) * 3 +
        sizeof(uint32_t *) * 3 + sizeof(uint32_t)));
}

int hv_android_jit_size(uint64_t requested_mb, size_t *bytes) {
    if (requested_mb < (HV_ANDROID_JIT_MIN_BYTES >> 20) ||
        requested_mb > (HV_ANDROID_JIT_MAX_BYTES >> 20)) return -1;
    *bytes = (size_t)requested_mb << 20;
    return 0;
}

int hv_android_memory_plan(uint64_t total, uint64_t available, uint64_t requested_mb, AndroidMemoryPlan *plan) {
    memset(plan, 0, sizeof *plan);
    if (requested_mb < 1024 || requested_mb > (UINT64_MAX >> 20)) return -1;
    uint64_t ram = requested_mb << 20;
    if (!hv_winvirt_ram_layout_valid(ram) || ram > SIZE_MAX) return -1;
    plan->ram_bytes = ram;
    plan->jit_bytes = HV_ANDROID_JIT_DEFAULT_BYTES;
    if (!total || available > total) return 0;
    uint64_t jit_headroom = total / 10 > 768 * MIB ? total / 10 : 768 * MIB;
    uint64_t overhead = 384 * MIB;
    if (available <= jit_headroom + overhead) return 0;
    uint64_t budget = available - jit_headroom - overhead;
    uint64_t ram_budget = ram + (ram >> HV_TLB_PAGE_BITS) * (5 + 8 * HV_MAX_CPUS);
    if (ram_budget >= budget) return 0;
    for (size_t jit_mb = 2048; jit_mb >= (HV_ANDROID_JIT_DEFAULT_BYTES >> 20); jit_mb -= 64) {
        if (hv_android_jit_budget(jit_mb * MIB) > budget - ram_budget) continue;
        plan->ram_bytes = ram;
        plan->jit_bytes = jit_mb * MIB;
        return 0;
    }
    return 0;
}

void *hv_android_ram_open(size_t bytes) {
    if (!bytes || bytes % (size_t)sysconf(_SC_PAGESIZE)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    int descriptor = (int)syscall(__NR_memfd_create, "windowsios-guest-ram", MFD_CLOEXEC);
    if (descriptor < 0) return MAP_FAILED;
    void *ram = MAP_FAILED;
    if (ftruncate(descriptor, (off_t)bytes) == 0)
        ram = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    int failure = errno;
    close(descriptor);
    errno = failure;
    return ram;
}

int hv_android_ram_prefault(void *ram, size_t bytes, const _Atomic int *cancelled) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    for (size_t offset = 0; offset < bytes; offset += page) {
        if (atomic_load(cancelled)) {
            errno = ECANCELED;
            return -1;
        }
        ((volatile uint8_t *)ram)[offset] = 0;
    }
    return 0;
}
