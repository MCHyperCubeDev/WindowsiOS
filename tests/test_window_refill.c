#include "android_cpu.h"
#include "machine.h"
#include "mmu.h"
#include "platform.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>

enum { WINDOWS = 193, BYTES = 16384, PAGE = 4096 };
static HvMachine machine;
static HvCpu cpus[2];
static _Alignas(16384) uint8_t backing[WINDOWS][BYTES], replacement[BYTES];
static const uint64_t base = 0xfc00000000ull;
static atomic_int running, ready;
static atomic_uint_fast64_t observed_seq;
static unsigned observations;
static uint64_t initial_seq;
#ifdef HV_WINDOW_WRAPPED
extern unsigned long long window_lookup_calls;
#endif

static HvTlbEntry *entry(HvCpu *cpu, uint64_t address) {
    return hv_tlb_ent(cpu, (address >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
}

static void fill(HvCpu *cpu, uint64_t address, uint8_t *expected) {
    hv_tlb_flush_va(cpu, address);
    uint64_t physical;
    assert(!hv_mmu_access(cpu, address, HV_ACC_READ, 1, &physical) && physical == address);
    HvTlbEntry *slot = entry(cpu, address);
    if (expected) {
        assert(slot->read_tag + HV_TLB_ADJ == address);
        assert((uint8_t *)(uintptr_t)(address + slot->addend) == expected);
    } else assert(slot->read_tag == HV_TLB_INVALID);
}

static void locality(void) {
    hv_cpu_reset(&cpus[0], &machine);
    for (unsigned i = 0; i < WINDOWS; i++)
        assert(!hv_machine_map_window(&machine, base + (uint64_t)i * BYTES * 2, backing[i], BYTES));
    uint64_t hits = cpus[0].pc_state->window_hint_hits;
    uint64_t scans = cpus[0].pc_state->window_hint_scans;
#ifdef HV_WINDOW_WRAPPED
    unsigned long long calls = window_lookup_calls;
#endif
    uint64_t started = hv_host_counter();
    for (unsigned repeat = 0; repeat < 100; repeat++)
        for (unsigned i = 0; i < WINDOWS; i++)
            for (unsigned page = 0; page < BYTES / PAGE; page++)
                fill(&cpus[0], base + (uint64_t)i * BYTES * 2 + page * PAGE, backing[i] + page * PAGE);
    hits = cpus[0].pc_state->window_hint_hits - hits;
    scans = cpus[0].pc_state->window_hint_scans - scans;
#ifndef HV_WINDOW_REFERENCE
    assert(scans == 100 * WINDOWS && hits == 300 * WINDOWS);
#endif
    printf("BENCH window locality fills=%u scans=%llu hits=%llu elapsed_ms=%.3f\n", 400 * WINDOWS,
        (unsigned long long)scans, (unsigned long long)hits, (hv_host_counter() - started) / 24000.0);
#ifdef HV_WINDOW_WRAPPED
    calls = window_lookup_calls - calls;
#ifdef HV_WINDOW_REFERENCE
    assert(calls == 400 * WINDOWS);
#else
    assert(calls == 100 * WINDOWS);
#endif
    printf("PASS: actual registry lookup calls=%llu\n", calls);
#endif
    for (unsigned i = 0; i < WINDOWS; i++)
        hv_machine_unmap_window(&machine, base + (uint64_t)i * BYTES * 2);
    puts("PASS: 77200 four-page mapped-window fills preserve exact host pointers");
}

static void invalidation(void) {
    assert(!hv_machine_map_window(&machine, base, backing[0], BYTES));
    hv_cpu_reset(&cpus[0], &machine);
    fill(&cpus[0], base, backing[0]);
    fill(&cpus[0], base + PAGE, backing[0] + PAGE);
    hv_machine_unmap_window(&machine, base);
    fill(&cpus[0], base, NULL);
    assert(!hv_machine_map_window(&machine, base, replacement, BYTES));
    fill(&cpus[0], base, replacement);
    fill(&cpus[0], base + PAGE, replacement + PAGE);
    hv_cpu_reset_index(&cpus[1], &machine, 1);
    fill(&cpus[1], base + PAGE, replacement + PAGE);
#ifndef HV_WINDOW_REFERENCE
    assert(cpus[0].pc_state->window_hint.host == replacement);
    assert(cpus[1].pc_state->window_hint.host == replacement);
    hv_cpu_reset(&cpus[0], &machine);
    assert(!cpus[0].pc_state->window_hint.size && cpus[1].pc_state->window_hint.size == BYTES);
#endif
    hv_machine_unmap_window(&machine, base);
    /* Shrinking the same PA range must not retain the old tail. */
    assert(!hv_machine_map_window(&machine, base, backing[0], PAGE));
    fill(&cpus[0], base, backing[0]);
    fill(&cpus[0], base + PAGE, NULL);
    fill(&cpus[1], base, backing[0]);
    hv_machine_unmap_window(&machine, base);
    machine.cpus[1] = NULL;
    machine.ncpus = 1;
    puts("PASS: unmap/remap/shrink, per-vCPU hints and CPU reset never retain stale window pointers");
}

static void guest_permissions(void) {
    static _Alignas(16384) uint64_t tables[2048];
    const uint64_t table_pa = 0x80000000ull, va = 0x20000;
    assert(!hv_machine_add_ram(&machine, table_pa, sizeof tables, tables, 0));
    assert(!hv_machine_map_window(&machine, base, backing[0], BYTES));
    hv_cpu_reset(&cpus[0], &machine);
    HvCpu *cpu = &cpus[0];
    tables[0] = (table_pa + PAGE) | 3;
    tables[512] = (table_pa + 2 * PAGE) | 3;
    tables[1024] = (table_pa + 3 * PAGE) | 3;
    uint64_t *leaf = &tables[1536 + va / PAGE];
    *leaf = base | 3 | 1u << 10 | 1u << 6; /* user/kernel RW */
    cpu->sctlr_el1 |= 1;
    cpu->mair_el1 = 0xff;
    cpu->tcr_el1 = 16 | 1u << 23 | 5ull << 32;
    cpu->ttbr0_el1 = table_pa;
    uint64_t physical;
    assert(!hv_mmu_access(cpu, va, HV_ACC_READ, 1, &physical) && physical == base);
    uint64_t epoch = machine.window_seq;
    *leaf |= 1u << 7; /* same physical window, read-only guest mapping */
    hv_tlb_flush_va(cpu, va);
    assert(!hv_mmu_access(cpu, va, HV_ACC_READ, 1, &physical));
    assert(hv_mmu_access(cpu, va, HV_ACC_WRITE, 1, &physical));
    HvTlbEntry *slot = hv_tlb_ent(cpu, va >> HV_TLB_PAGE_BITS, 1);
    assert(slot->read_tag + HV_TLB_ADJ == va && slot->write_tag == HV_TLB_INVALID);
    cpu->pstate_extra = HV_PSTATE_PAN;
    hv_tlb_flush_va(cpu, va);
    assert(hv_mmu_access(cpu, va, HV_ACC_READ, 1, &physical));
    cpu->pstate_extra = 0;
    *leaf = base | 3 | 1u << 10; /* kernel-only */
    hv_tlb_flush_va(cpu, va);
    assert(hv_mmu_access(cpu, va, HV_ACC_READ, 0, &physical));
    assert(!hv_mmu_access(cpu, va, HV_ACC_WRITE, 1, &physical));
    assert(machine.window_seq == epoch);
    hv_machine_unmap_window(&machine, base);
    puts("PASS: cached PA window cannot bypass guest read-only, PAN or EL0 permissions without any window-epoch change");
}

static void *reader(void *unused) {
    (void)unused;
    HvCpu *cpu = &cpus[0];
    unsigned page = 0;
    unsigned stable_pages = 0;
    uint64_t last_seq = UINT64_MAX;
    while (atomic_load(&running)) {
        hv_cpu_process_requests(cpu);
        uint64_t address = base + (page++ % (BYTES / PAGE)) * PAGE;
        hv_tlb_flush_va(cpu, address);
        uint64_t seq = __atomic_load_n(&machine.window_seq, __ATOMIC_ACQUIRE), physical;
        assert(!hv_mmu_access(cpu, address, HV_ACC_READ, 1, &physical));
        HvTlbEntry copy = *entry(cpu, address);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(seq & 1) && seq == __atomic_load_n(&machine.window_seq, __ATOMIC_RELAXED)) {
            uint64_t delta = seq - initial_seq;
            if (delta % 4 == 2) assert(copy.read_tag == HV_TLB_INVALID);
            else {
                assert(delta % 4 == 0 && copy.read_tag + HV_TLB_ADJ == address);
                uint8_t *bank = delta && ((delta / 4 - 1) & 1) ? replacement : backing[0];
                assert((uint8_t *)(uintptr_t)(address + copy.addend) == bank + (address - base));
            }
            observations++;
            stable_pages = seq == last_seq ? stable_pages + 1 : 1;
            last_seq = seq;
            if (stable_pages >= BYTES / PAGE) atomic_store(&observed_seq, seq);
        }
        atomic_store(&ready, 1);
    }
    return NULL;
}

static void mutation_race(void) {
    hv_cpu_reset(&cpus[0], &machine);
    assert(!hv_machine_map_window(&machine, base, backing[0], BYTES));
    initial_seq = machine.window_seq;
    observations = 0;
    atomic_store(&running, 1);
    atomic_store(&ready, 0);
    atomic_store(&observed_seq, UINT64_MAX);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, reader, NULL));
    while (!atomic_load(&ready)) sched_yield();
    for (unsigned i = 0; i < 1000; i++) {
        hv_machine_unmap_window(&machine, base);
        uint64_t seq = __atomic_load_n(&machine.window_seq, __ATOMIC_ACQUIRE);
        while (atomic_load(&observed_seq) != seq) sched_yield();
        assert(!hv_machine_map_window(&machine, base, i & 1 ? replacement : backing[0], BYTES));
        seq = __atomic_load_n(&machine.window_seq, __ATOMIC_ACQUIRE);
        while (atomic_load(&observed_seq) != seq) sched_yield();
    }
    atomic_store(&running, 0);
    assert(!pthread_join(thread, NULL));
    assert(observations >= 8000);
    hv_machine_unmap_window(&machine, base);
    printf("PASS: 1000 concurrent unmap/remap cycles, %u stable-epoch pointer/miss observations\n", observations);
}

int main(void) {
    char error[256];
    assert(!hv_android_cpu_check(error, sizeof error));
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 8u << 20));
    locality();
    invalidation();
    guest_permissions();
    mutation_race();
    hv_machine_free(&machine);
    puts("PASS: mapped-window refill hint tests");
    return 0;
}
