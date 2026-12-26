#include "machine.h"
#include "mmu.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

enum { PAGE = 4096, PAGES = HV_STASH_CAP, ROUNDS = 256 };
static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint8_t memory[PAGES * PAGE], rom[PAGE], window[PAGE];
static const uint64_t key = (11ull << 48) | 0x100000, user_va = 0x100000000ull;
static uint32_t go, done, quit;
static uint64_t during_restore;
#ifdef HV_STASH_FENCE_COUNT
static int count_fences;
static uint64_t fences;
void hv_test_fence(int order) {
    __atomic_thread_fence(order);
    if (count_fences) fences++;
}
#endif

/* Exercise the real save/restore path, including all three permission tables. */
static void prepare(unsigned count, unsigned kind, unsigned aliases) {
    hv_cpu_reset(&cpu, &machine);
    HvRam *ram = &machine.ram[0];
    memset(ram->code_pages, 0, PAGES);
    memset(ram->whint, 0, PAGES * HV_MAX_CPUS * sizeof *ram->whint);
    for (unsigned i = 0; i < count; i++) {
        uint64_t va = user_va + (uint64_t)i * PAGE;
        unsigned table = i % 3;
        HvTlbEntry *entry = hv_tlb_ent(&cpu, i, table);
        uint8_t *host = memory + (aliases ? (i % aliases) : i) * PAGE;
        if (kind == 2 && i % 4 == 0) host = window;
        if (kind == 2 && i % 4 == 1) host = rom;
        entry->read_tag = va - HV_TLB_ADJ;
        entry->write_tag = kind == 1 || (kind == 2 && i % 4 == 1) ? HV_TLB_INVALID : va - HV_TLB_ADJ;
        entry->addend = (int64_t)((uint64_t)(uintptr_t)host - va);
        entry->exec_tag = hv_exec_key(va, entry->addend);
        cpu.user_fills[i] = (uint16_t)hv_tlb_code(i, table);
    }
    cpu.nuser_fills = count;
    hv_tlb_switch_user(&cpu, key, 0);
    assert(!cpu.nuser_fills);
}

static void check(unsigned count, unsigned kind, unsigned aliases, int all_code) {
    assert(cpu.nuser_fills == count && !(cpu.pc_state->walk_seq & 1));
    for (unsigned i = 0; i < count; i++) {
        uint64_t va = user_va + (uint64_t)i * PAGE;
        unsigned pg = aliases ? i % aliases : i;
        HvTlbEntry *entry = hv_tlb_ent(&cpu, i, i % 3);
        assert(entry->read_tag == va - HV_TLB_ADJ);
        assert(entry->exec_tag == hv_exec_key(va, entry->addend));
        uint8_t *host = memory + pg * PAGE;
        if (kind == 2 && i % 4 == 0) host = window;
        if (kind == 2 && i % 4 == 1) host = rom;
        assert(va + entry->addend == (uint64_t)(uintptr_t)host);
        int denied = kind == 1 || (kind == 2 && i % 4 < 2) || all_code;
        if (denied) assert(entry->write_tag == HV_TLB_INVALID);
        else assert(entry->write_tag == va - HV_TLB_ADJ);
    }
}

static void restore(unsigned count, unsigned kind, unsigned aliases, int all_code) {
#ifdef HV_STASH_FENCE_COUNT
    fences = 0;
    count_fences = 1;
#endif
    hv_tlb_switch_user(&cpu, 0, key);
#ifdef HV_STASH_FENCE_COUNT
    count_fences = 0;
    unsigned writable_ram = kind == 1 ? 0 : kind == 2 ? count / 2 : count;
#ifdef HV_STASH_REFERENCE
    assert(fences == writable_ram);
#else
    assert(fences == (writable_ram != 0));
#endif
    printf("FENCES entries=%u kind=%u aliases=%u code=%d count=%llu\n",
        count, kind, aliases, all_code, (unsigned long long)fences);
#endif
    check(count, kind, aliases, all_code);
}

static void matrix(void) {
    const unsigned sizes[] = {1, 8, 64, HV_STASH_CAP};
    unsigned checks = 0;
    for (unsigned layout = 0; layout < 2; layout++) {
        hv_tlb_tmajor = layout;
        for (unsigned size = 0; size < sizeof sizes / sizeof *sizes; size++)
            for (unsigned kind = 0; kind < 3; kind++)
                for (unsigned aliases = 0; aliases < 2; aliases++)
                    for (unsigned code = 0; code < 2; code++) {
                        unsigned count = sizes[size], pages = aliases ? 1 : 0;
                        prepare(count, kind, pages);
                        if (code) memset(machine.ram[0].code_pages, 1, PAGES);
                        restore(count, kind, pages, code);
                        checks++;
                        if (!code && kind == 0) {
                            /* Hints published by restore must protect a later translation too. */
                            for (unsigned pg = 0; pg < (pages ? pages : count); pg++) {
                                __atomic_store_n(&machine.ram[0].code_pages[pg], 1, __ATOMIC_SEQ_CST);
                                hv_tlb_protect_code_page(&cpu, &machine.ram[0], pg);
                            }
                            check(count, kind, pages, 1);
                        }
                    }
    }
    printf("PASS: %u stash restores preserve read/exec/write tags, RAM/window/ROM, aliases and later code protection across two TLB layouts\n",
        checks);
}

static void *protect(void *unused) {
    (void)unused;
    unsigned sequence = 0;
    while (!__atomic_load_n(&quit, __ATOMIC_ACQUIRE)) {
        unsigned next = __atomic_load_n(&go, __ATOMIC_ACQUIRE);
        if (next == sequence) continue;
        sequence = next;
        /* Alternate order so publication can race either end of a restore. */
        for (unsigned i = 0; i < PAGES; i++) {
            unsigned pg = sequence & 1 ? i : PAGES - 1 - i;
            if (__atomic_load_n(&cpu.pc_state->walk_seq, __ATOMIC_SEQ_CST) & 1) during_restore++;
            __atomic_store_n(&machine.ram[0].code_pages[pg], 1, __ATOMIC_SEQ_CST);
            hv_tlb_protect_code_page(&cpu, &machine.ram[0], pg);
        }
        __atomic_store_n(&done, sequence, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void concurrent(void) {
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, protect, NULL));
    for (unsigned round = 1; round <= ROUNDS; round++) {
        hv_tlb_tmajor = round & 1;
        prepare(PAGES, 0, 0);
        __atomic_store_n(&go, round, __ATOMIC_RELEASE);
        hv_tlb_switch_user(&cpu, 0, key);
        while (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != round) {}
        check(PAGES, 0, 0, 1);
    }
    __atomic_store_n(&quit, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(thread, NULL));
    assert(during_restore);
    printf("PASS: %u concurrent restore/code-publication rounds protect %u writable mappings without stale tags; %llu publications overlap restore\n",
        ROUNDS, ROUNDS * PAGES, (unsigned long long)during_restore);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!hv_machine_init(&machine, 8u << 20));
    assert(!hv_machine_add_ram(&machine, 0x100000, sizeof memory, memory, 0));
    assert(!hv_machine_add_ram(&machine, 0x900000, sizeof rom, rom, 1));
    matrix();
    concurrent();
    hv_machine_free(&machine);
    return 0;
}
