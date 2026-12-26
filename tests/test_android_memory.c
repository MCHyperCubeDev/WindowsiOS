#include "android_memory.h"
#include "machine.h"
#include "winvirt.h"
#include <assert.h>
#include <stdio.h>

int test_android_memory(void) {
    const uint64_t mib = 1ull << 20;
    AndroidMemoryPlan plan;
    assert(!hv_android_memory_plan(16 * 1024 * mib, 14 * 1024 * mib, 6144, &plan));
    assert(plan.ram_bytes == 6144 * mib && plan.jit_bytes >= HV_ANDROID_JIT_DEFAULT_BYTES);
    assert(!hv_android_memory_plan(16 * 1024 * mib, 14 * 1024 * mib, 1537, &plan));
    assert(plan.ram_bytes == 1537 * mib);
    assert(!hv_android_memory_plan(12 * 1024 * mib, 4 * 1024 * mib, 4096, &plan) &&
        plan.ram_bytes == 4096 * mib && plan.jit_bytes == HV_ANDROID_JIT_DEFAULT_BYTES);
    assert(!hv_android_memory_plan(0, 0, 4096, &plan) && plan.ram_bytes == 4096 * mib);
    assert(!hv_android_memory_plan(1024 * mib, 0, 8192, &plan) && plan.ram_bytes == 8192 * mib);
    assert(!hv_android_memory_plan(1024 * mib, 2048 * mib, 4096, &plan) &&
        plan.ram_bytes == 4096 * mib && plan.jit_bytes == HV_ANDROID_JIT_DEFAULT_BYTES);
    assert(hv_android_memory_plan(UINT64_MAX, UINT64_MAX, UINT64_MAX, &plan) == -1);
    assert(hv_android_memory_plan(UINT64_MAX, UINT64_MAX, 262144, &plan) == -1);
    assert(hv_android_memory_plan(16 * 1024 * mib, 14 * 1024 * mib, 1023, &plan) == -1);
    assert(hv_winvirt_ram_layout_valid(WINVIRT_PCIE_ECAM_PA - WINVIRT_RAM_PA));
    assert(!hv_winvirt_ram_layout_valid(WINVIRT_PCIE_ECAM_PA - WINVIRT_RAM_PA + mib));
    uint64_t minimum = 768 * mib + 384 * mib + 1024 * mib +
        ((1024 * mib) >> HV_TLB_PAGE_BITS) * (5 + 8 * HV_MAX_CPUS) + hv_android_jit_budget(512 * mib);
    assert(!hv_android_memory_plan(4 * 1024 * mib, minimum, 1024, &plan));
    assert(plan.ram_bytes == 1024 * mib && plan.jit_bytes == 512 * mib);
    assert(!hv_android_memory_plan(4 * 1024 * mib, minimum - 1, 1024, &plan) &&
        plan.ram_bytes == 1024 * mib && plan.jit_bytes == 512 * mib);
    puts("PASS: exact custom RAM without budget rejection, unavailable memory stats, overflow and address overlap");
    return 0;
}
