#include "machine.h"
#include "mmu.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

enum { PAGE = 4096, PAGES = HV_KERNEL_FILLS + 8 };
static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint8_t memory[PAGES * PAGE];
static const uint64_t low = 0x10000000, high = 0xffff800010000000ull;
static unsigned fixtures, overflowed, peak;
static unsigned requested, posted, quit, remote_results[3];
static uint64_t posted_sequence;

static HvTlbEntry *entry(uint64_t address, int table) {
    return hv_tlb_ent(&cpu, address >> HV_TLB_PAGE_BITS & (HV_TLB_SIZE - 1), table);
}

static void fill(uint64_t address, int table) {
    cpu.pstate_extra = table == 2 ? HV_PSTATE_PAN : 0;
    uint64_t pa;
    assert(!hv_mmu_access(&cpu, address, HV_ACC_READ, table != 0, &pa));
    assert(pa == address && entry(address, table)->read_tag == address - HV_TLB_ADJ);
    uint64_t base = address >> 55 & 1 ? high : low;
    assert(address + entry(address, table)->addend == (uint64_t)(uintptr_t)(memory + (address - base)));
}

static void churn(unsigned kernel, unsigned table, unsigned varied) {
    hv_cpu_reset(&cpu, &machine);
    uint64_t base = kernel ? high : low;
    uint32_t cap = kernel ? HV_KERNEL_FILLS : HV_USER_FILLS;
    uint32_t *count = kernel ? &cpu.nkernel_fills : &cpu.nuser_fills;
    uint64_t kept = base + 16 * PAGE;
    fill(kept, table);
    unsigned rounds = cap * 3 + 19;
    for (unsigned i = 0; i < rounds; i++) {
        uint64_t address = base + (varied ? i % 8 : 0) * PAGE;
        hv_tlb_flush_va(&cpu, address);
        fill(address, table);
        assert(entry(kept, table)->read_tag == kept - HV_TLB_ADJ);
        if (*count > peak) peak = *count;
    }
    overflowed += *count > cap;
#ifndef HV_FILL_REFERENCE
    assert(*count <= cap);
    assert(cpu.pc_state->fill_compactions[kernel] >= 3);
#else
    assert(*count == cap + 1);
#endif
    uint64_t key = (11ull << 48) | 0x200000;
    if (!kernel) {
        hv_tlb_switch_user(&cpu, key, 0);
        assert(entry(kept, table)->read_tag == HV_TLB_INVALID);
        hv_tlb_switch_user(&cpu, 0, key);
        assert(entry(kept, table)->read_tag == kept - HV_TLB_ADJ);
    }
    if (kernel) hv_tlb_flush_kernel(&cpu);
    else hv_tlb_flush_user(&cpu);
    assert(entry(kept, table)->read_tag == HV_TLB_INVALID);
    for (unsigned i = 0; i < 8; i++) assert(entry(base + i * PAGE, table)->read_tag == HV_TLB_INVALID);
    fixtures++;
}

static void unique_overflow(unsigned kernel) {
    hv_cpu_reset(&cpu, &machine);
    uint64_t base = kernel ? high : low;
    unsigned cap = kernel ? HV_KERNEL_FILLS : HV_USER_FILLS;
    for (unsigned i = 0; i <= cap; i++) fill(base + (uint64_t)i * PAGE, i % 3);
    assert((kernel ? cpu.nkernel_fills : cpu.nuser_fills) == cap + 1);
    if (kernel) hv_tlb_flush_kernel(&cpu);
    else hv_tlb_flush_user(&cpu);
    for (unsigned i = 0; i <= cap; i++)
        assert(entry(base + (uint64_t)i * PAGE, i % 3)->read_tag == HV_TLB_INVALID);
}

static void replacement_and_tags(void) {
    hv_cpu_reset(&cpu, &machine);
    /* Low/high addresses collide in each table. Alternate the owning half;
       the compacted list may discard the now-opposite records only. */
    for (unsigned i = 0; i < HV_KERNEL_FILLS * 3; i++) {
        fill(low, i % 3);
        fill(high, i % 3);
    }
    for (unsigned t = 0; t < 3; t++) fill(low + PAGE, t);
    hv_tlb_flush_kernel(&cpu);
    for (unsigned t = 0; t < 3; t++) {
        assert(entry(high, t)->read_tag == HV_TLB_INVALID);
        assert(entry(low + PAGE, t)->read_tag == low + PAGE - HV_TLB_ADJ);
    }
    hv_tlb_flush_user(&cpu);
    for (unsigned t = 0; t < 3; t++) assert(entry(low + PAGE, t)->read_tag == HV_TLB_INVALID);

    /* Exec-only and write-only records must survive compaction too. */
    hv_cpu_reset(&cpu, &machine);
    fill(low + 16 * PAGE, 0);
    fill(low + 17 * PAGE, 1);
    entry(low + 16 * PAGE, 0)->read_tag = HV_TLB_INVALID;
    entry(low + 16 * PAGE, 0)->write_tag = HV_TLB_INVALID;
    entry(low + 17 * PAGE, 1)->read_tag = HV_TLB_INVALID;
    entry(low + 17 * PAGE, 1)->exec_tag = HV_TLB_INVALID;
    for (unsigned i = 0; i < HV_USER_FILLS * 2 + 3; i++) {
        hv_tlb_flush_va(&cpu, low);
        fill(low, 1);
    }
    hv_tlb_flush_user(&cpu);
    assert(entry(low + 16 * PAGE, 0)->exec_tag == HV_TLB_INVALID);
    assert(entry(low + 17 * PAGE, 1)->write_tag == HV_TLB_INVALID);
}

static void range_preservation(void) {
    hv_cpu_reset(&cpu, &machine);
    fill(low + 16 * PAGE, 1);
    for (unsigned i = 0; i < HV_USER_FILLS * 3 + 19; i++) {
        hv_tlb_flush_va(&cpu, low);
        fill(low, 1);
    }
    hv_tlb_flush_user_range(&cpu, low, PAGE);
    assert(entry(low, 1)->read_tag == HV_TLB_INVALID);
#ifndef HV_FILL_REFERENCE
    assert(entry(low + 16 * PAGE, 1)->read_tag == low + 16 * PAGE - HV_TLB_ADJ);
#else
    assert(entry(low + 16 * PAGE, 1)->read_tag == HV_TLB_INVALID);
#endif
}

static void *invalidate(void *unused) {
    (void)unused;
    unsigned sequence = 0;
    while (!__atomic_load_n(&quit, __ATOMIC_ACQUIRE)) {
        unsigned next = __atomic_load_n(&requested, __ATOMIC_ACQUIRE);
        if (next == sequence) continue;
        sequence = next;
        int result = hv_tlbi_drop_remote_va(&cpu, low, -1);
        remote_results[result + 1]++;
        posted_sequence = hv_cpu_post(&cpu, HV_REQ_TLB_ALL);
        __atomic_store_n(&posted, sequence, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void concurrent_requests(void) {
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, invalidate, NULL));
    for (unsigned round = 1; round <= 128; round++) {
        hv_tlb_tmajor = round & 1;
        hv_cpu_reset(&cpu, &machine);
        for (unsigned i = 0; i < HV_USER_FILLS; i++) {
            hv_tlb_flush_va(&cpu, low);
            fill(low, 1);
        }
        assert(cpu.nuser_fills == HV_USER_FILLS);
        __atomic_store_n(&requested, round, __ATOMIC_RELEASE);
        hv_tlb_flush_va(&cpu, low);
        uint64_t pa;
        cpu.pstate_extra = 0;
        /* A remote invalidate may clear the tag before this call returns.
           Check the completed walk here, then the final ACK and invalid tags. */
        assert(!hv_mmu_access(&cpu, low, HV_ACC_READ, 1, &pa) && pa == low);
        while (__atomic_load_n(&posted, __ATOMIC_ACQUIRE) != round) {}
        hv_cpu_process_requests(&cpu);
        assert(__atomic_load_n(&cpu.pc_state->ack_seq, __ATOMIC_ACQUIRE) == posted_sequence);
        assert(entry(low, 1)->read_tag == HV_TLB_INVALID && !cpu.nuser_fills);
        assert(!(cpu.pc_state->walk_seq & 1));
    }
    __atomic_store_n(&quit, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(thread, NULL));
    printf("PASS: 128 fill-capacity/remote-invalidation rounds retain exact queued flush acknowledgements (remote results %u/%u/%u)\n",
        remote_results[0], remote_results[1], remote_results[2]);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 8u << 20));
    assert(!hv_machine_add_ram(&machine, low, sizeof memory, memory, 0));
    /* Install before a vCPU exists, so no nonrunning target needs to ACK. */
    assert(!hv_machine_map_window(&machine, high, memory, sizeof memory));
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned kernel = 0; kernel < 2; kernel++)
            for (unsigned table = 0; table < 3; table++)
                for (unsigned varied = 0; varied < 2; varied++) churn(kernel, table, varied);
        unique_overflow(0);
        unique_overflow(1);
        replacement_and_tags();
        range_preservation();
    }
    printf("PASS: %u invalidate/refill churn fixtures, overflowed_lists=%u peak_records=%u\n",
        fixtures, overflowed, peak);
    puts("PASS: true unique overflow keeps full scan; half replacement, exec/write-only tags, stash and range flush remain exact");
    concurrent_requests();
    hv_machine_free(&machine);
    return 0;
}
