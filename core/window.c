#include "machine.h"
#include "mmu.h"

#include <limits.h>
#include <stdlib.h>

static HvWindow *window_at(HvMachine *machine, int index) {
    HvWindowBlock *block = __atomic_load_n(&machine->windows, __ATOMIC_ACQUIRE);
    while (block && index >= HV_WINDOWS_PER_BLOCK) {
        block = __atomic_load_n(&block->next, __ATOMIC_ACQUIRE);
        index -= HV_WINDOWS_PER_BLOCK;
    }
    return block ? &block->entries[index] : NULL;
}

/* Called with guest SIMD live from the lightweight TLB refill. Caller-owned
   storage avoids Android's __emutls_get_address (which may allocate/use SIMD). */
#ifdef __ANDROID__
__attribute__((visibility("protected")))
#endif
int hv_window_lookup(HvMachine *machine, uint64_t address, HvWindow *found) {
    for (;;) {
        uint64_t sequence = __atomic_load_n(&machine->window_seq, __ATOMIC_ACQUIRE);
        if (sequence & 1) continue;
        int count = __atomic_load_n(&machine->nwindows, __ATOMIC_RELAXED);
        int matched = 0;
        HvWindowBlock *block = __atomic_load_n(&machine->windows, __ATOMIC_ACQUIRE);
        for (int index = 0; index < count; index++) {
            if (!block) break;
            if (index && index % HV_WINDOWS_PER_BLOCK == 0)
                block = __atomic_load_n(&block->next, __ATOMIC_ACQUIRE);
            if (!block) break;
            HvWindow *entry = &block->entries[index % HV_WINDOWS_PER_BLOCK];
            HvWindow window = {
                __atomic_load_n(&entry->pa, __ATOMIC_RELAXED),
                __atomic_load_n(&entry->size, __ATOMIC_RELAXED),
                __atomic_load_n(&entry->host, __ATOMIC_RELAXED)};
            if (address - window.pa < window.size) {
                *found = window;
                matched = 1;
                break;
            }
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (sequence == __atomic_load_n(&machine->window_seq, __ATOMIC_RELAXED))
            return matched;
    }
}

HvWindow *hv_window_of(HvMachine *machine, uint64_t address) {
    static __thread HvWindow found;
    return hv_window_lookup(machine, address, &found) ? &found : NULL;
}

static void window_barrier(HvMachine *machine) {
    uint64_t sequences[HV_MAX_CPUS] = {0};
    for (int index = 0; index < machine->ncpus; index++) {
        HvCpu *cpu = machine->cpus[index];
        if (!cpu) continue;
        if (cpu == hv_self) hv_tlb_flush(cpu);
        else sequences[index] = hv_cpu_post(cpu, HV_REQ_TLB_ALL);
    }
    if (hv_self) hv_cpu_sync_all(hv_self, sequences);
    else for (int index = 0; index < machine->ncpus; index++)
        if (machine->cpus[index] && sequences[index])
            hv_cpu_sync(NULL, machine->cpus[index], sequences[index]);
    hv_machine_kick_all(machine);
}

int hv_machine_map_window(HvMachine *machine, uint64_t address, void *host, uint64_t size) {
    const uint64_t page = 1ull << HV_TLB_PAGE_BITS;
    if (!host || !size || address > UINT64_MAX - size ||
        address > UINT64_MAX - (page - 1)) return -1;
    uint64_t start = (address + page - 1) & ~(page - 1);
    uint64_t end = (address + size) & ~(page - 1);
    if (end <= start) return -1;
    hv_dev_lock(machine);
    for (int index = 0; index < machine->nwindows; index++) {
        HvWindow *entry = window_at(machine, index);
        if (start < entry->pa + entry->size && entry->pa < end) {
            hv_dev_unlock(machine);
            return -1;
        }
    }
    for (int index = 0; index < machine->nram; index++)
        if (start < machine->ram[index].pa + machine->ram[index].size &&
            machine->ram[index].pa < end) {
            hv_dev_unlock(machine);
            return -1;
        }
    if (machine->nwindows == INT_MAX) {
        hv_dev_unlock(machine);
        return -1;
    }
    HvWindow *entry = window_at(machine, machine->nwindows);
    if (!entry) {
        HvWindowBlock *block = calloc(1, sizeof *block);
        if (!block) {
            hv_dev_unlock(machine);
            return -1;
        }
        HvWindowBlock **link = &machine->windows;
        while (__atomic_load_n(link, __ATOMIC_ACQUIRE))
            link = &(*link)->next;
        __atomic_store_n(link, block, __ATOMIC_RELEASE);
        entry = &block->entries[0];
    }
    __atomic_fetch_add(&machine->window_seq, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&entry->pa, start, __ATOMIC_RELAXED);
    __atomic_store_n(&entry->size, end - start, __ATOMIC_RELAXED);
    __atomic_store_n(&entry->host, (uint8_t *)host + (start - address), __ATOMIC_RELAXED);
    __atomic_add_fetch(&machine->nwindows, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&machine->window_seq, 1, __ATOMIC_RELEASE);
    hv_dev_unlock(machine);
    window_barrier(machine);
    return 0;
}

void hv_machine_unmap_window(HvMachine *machine, uint64_t address) {
    const uint64_t page = 1ull << HV_TLB_PAGE_BITS;
    if (address > UINT64_MAX - (page - 1)) return;
    uint64_t start = (address + page - 1) & ~(page - 1);
    hv_dev_lock(machine);
    for (int index = 0; index < machine->nwindows; index++) {
        HvWindow *entry = window_at(machine, index);
        if (entry->pa != start) continue;
        __atomic_fetch_add(&machine->window_seq, 1, __ATOMIC_ACQ_REL);
        int last = __atomic_sub_fetch(&machine->nwindows, 1, __ATOMIC_RELAXED);
        HvWindow *tail = window_at(machine, last);
        __atomic_store_n(&entry->pa, tail->pa, __ATOMIC_RELAXED);
        __atomic_store_n(&entry->size, tail->size, __ATOMIC_RELAXED);
        __atomic_store_n(&entry->host, tail->host, __ATOMIC_RELAXED);
        __atomic_fetch_add(&machine->window_seq, 1, __ATOMIC_RELEASE);
        hv_dev_unlock(machine);
        window_barrier(machine);
        return;
    }
    hv_dev_unlock(machine);
}

void hv_machine_free_windows(HvMachine *machine) {
    HvWindowBlock *block = machine->windows;
    while (block) {
        HvWindowBlock *next = block->next;
        free(block);
        block = next;
    }
    machine->windows = NULL;
    machine->nwindows = 0;
    machine->window_seq = 0;
}
