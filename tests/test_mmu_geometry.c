/* Compare complete walk results with a pre-change binary, then time warm walks.
   Passing an output path writes every result without struct padding or pointers. */
#include "machine.h"
#include "mmu.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PT_PA 0x80000000ull
#define PT_SIZE (1u << 20)
#define LEAF_PA (PT_PA + 0xf0000)
#define AF (1ull << 10)
#define TABLE_RESTRICTIONS (15ull << 59)

static HvMachine machine;
static HvCpu cpu;
static uint8_t *tables;
static _Alignas(16384) uint8_t firmware[4096];
static unsigned used, checks;
static uint64_t fingerprint = 0xcbf29ce484222325ull;
#ifdef HV_MMU_COMPARE
extern void hv_mmu_walk_baseline(HvCpu *, uint64_t, HvAccess, int, HvWalk *);
#endif

static uint64_t *host(uint64_t pa) {
    assert(pa >= PT_PA && pa - PT_PA < PT_SIZE);
    return (uint64_t *)(tables + pa - PT_PA);
}

static uint64_t allocate_table(void) {
    uint64_t pa = PT_PA + used;
    used += 65536;
    assert(used <= 0xf0000);
    memset(host(pa), 0, 65536);
    return pa;
}

static unsigned granule(unsigned tg, unsigned hi) {
    return hi ? (tg == 1 ? 14 : tg == 3 ? 16 : 12) : (tg == 2 ? 14 : tg == 1 ? 16 : 12);
}

static uint64_t *fixture(unsigned hi, unsigned tg, unsigned tsz, uint64_t *va, int restrict_tables) {
    used = 0;
    uint64_t root = allocate_table();
    unsigned bits = tsz < 16 ? 48 : tsz > 39 ? 25 : 64 - tsz;
    unsigned g = granule(tg, hi), stride = g - 3;
    unsigned first = 4 - (bits - g + stride - 1) / stride;
    *va = hi ? 0xffffffffff800000ull : 0x400000;
    cpu.ttbr0_el1 = cpu.ttbr1_el1 = root;
    cpu.tcr_el1 = hi ? (uint64_t)tsz << 16 | (uint64_t)tg << 30 : tsz | (uint64_t)tg << 14;
    cpu.sctlr_el1 = 1;
    cpu.mair_el1 = 0x44ff;
    uint64_t table = root;
    for (unsigned level = first; level <= 3; level++) {
        unsigned shift = g + stride * (3 - level), index_bits = level == first ? bits - shift : stride;
        uint64_t *entry = host(table) + ((*va >> shift) & ((1ull << index_bits) - 1));
        if (level == 3) return entry;
        table = allocate_table();
        *entry = table | 3 | (restrict_tables ? TABLE_RESTRICTIONS : 0);
    }
    abort();
}

static void record(FILE *output, const HvWalk *walk) {
    uint64_t words[] = {walk->pa, walk->fsc, (uint64_t)walk->s1ptw, walk->block_size,
        walk->r | (uint64_t)walk->w << 8 | (uint64_t)walk->x << 16 | (uint64_t)walk->attr << 24};
    if (output) assert(fwrite(words, sizeof words, 1, output) == 1);
    for (unsigned i = 0; i < sizeof words / sizeof *words; i++)
        fingerprint = (fingerprint ^ words[i]) * 0x100000001b3ull;
}

static void controls_test(FILE *output) {
    const unsigned sizes[] = {0, 15, 16, 25, 39, 40, 63};
    for (unsigned hi = 0; hi < 2; hi++)
        for (unsigned tg = 0; tg < 4; tg++)
            for (unsigned size = 0; size < sizeof sizes / sizeof *sizes; size++) {
                uint64_t va;
                uint64_t *leaf = fixture(hi, tg, sizes[size], &va, 1);
                uint64_t base_tcr = cpu.tcr_el1;
                for (unsigned control = 0; control < 16; control++) {
                    cpu.tcr_el1 = base_tcr |
                        (uint64_t)(control & 1) << (hi ? 38 : 37) |
                        (uint64_t)(control >> 1 & 1) << (hi ? 52 : 51) |
                        (uint64_t)(control >> 2 & 1) << (hi ? 23 : 7) |
                        (uint64_t)(control >> 3 & 1) << (hi ? 42 : 41);
                    for (unsigned permissions = 0; permissions < 16; permissions++) {
                        *leaf = LEAF_PA | (uint64_t)(permissions & 3) << 6 |
                            (permissions & 4 ? AF : 0) | (permissions & 8 ? 3 : 0) | 1ull << 2;
                        cpu.pstate_extra = permissions & 1 ? HV_PSTATE_PAN : 0;
                        cpu.sctlr_el1 = 1 | (permissions & 2 ? 1ull << 19 : 0);
                        for (unsigned el = 0; el < 2; el++)
                            for (unsigned access = 0; access < 3; access++)
                                for (unsigned tag = 0; tag < 2; tag++) {
                                    uint64_t address = va + 0x24;
                                    if (tag) address = (address & 0x00ffffffffffffffull) | 0x5aull << 56;
                                    HvWalk cold, warm;
                                    hv_mmu_walk(&cpu, address, (HvAccess)access, el, &cold);
                                    hv_mmu_walk(&cpu, address, (HvAccess)access, el, &warm);
                                    assert(cold.pa == warm.pa && cold.fsc == warm.fsc &&
                                        cold.s1ptw == warm.s1ptw && cold.block_size == warm.block_size &&
                                        cold.r == warm.r && cold.w == warm.w && cold.x == warm.x && cold.attr == warm.attr);
                                    record(output, &warm);
                                    checks++;
                                }
                    }
                }
            }
    printf("RESULT controls=%u fingerprint=%016llx\n", checks, (unsigned long long)fingerprint);
}

static void live_state_tests(void) {
    uint64_t va;
    uint64_t *leaf = fixture(0, 0, 16, &va, 0);
    *leaf = LEAF_PA | 3 | AF | 1ull << 6;
    cpu.pstate_extra = 0;
    HvWalk walk;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    assert(!walk.fsc && walk.pa == LEAF_PA);
    *leaf = (LEAF_PA - 4096) | 3 | AF | 1ull << 6;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    assert(!walk.fsc && walk.pa == LEAF_PA - 4096);
    *leaf |= 2ull << 6; /* permissions change without changing the TCR */
    hv_mmu_walk(&cpu, va, HV_ACC_WRITE, 0, &walk);
    assert(walk.fsc == HV_FSC_PERMISSION(3));
    cpu.pstate_extra = HV_PSTATE_PAN;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 1, &walk);
    assert(walk.fsc == HV_FSC_PERMISSION(3));
    cpu.pstate_extra = 0;
    cpu.mair_el1 = 0x17;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    assert(!walk.fsc && walk.attr == 0x17);
    uint64_t root = cpu.ttbr0_el1;
    cpu.ttbr0_el1 = 0xdead0000;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    assert(walk.s1ptw && walk.fsc == 0x14);
    cpu.ttbr0_el1 = root;
    cpu.sctlr_el1 = 0;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    assert(!walk.fsc && walk.pa == va && !walk.attr);
    cpu.sctlr_el1 = 1;
    *leaf = LEAF_PA | 3 | AF | 1ull << 6;
    cpu.tcr_el1 |= 1ull << 7;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    assert(walk.fsc == HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 &= ~(1ull << 7);
    HvPerCpu *saved = cpu.pc_state;
    cpu.pc_state = NULL;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 0, &walk);
    cpu.pc_state = saved;
    assert(!walk.fsc && walk.pa == LEAF_PA);
    checks += 10;
    puts("PASS: live descriptor, permissions, PAN, MAIR, TTBR, MMU toggle and context-free walk");
}

static void benchmark(void) {
    for (unsigned hi = 0; hi < 2; hi++)
        for (unsigned kind = 0; kind < 3; kind++) {
            const unsigned tg0[] = {0, 2, 1}, tg1[] = {2, 1, 3};
            uint64_t va;
            uint64_t *leaf = fixture(hi, hi ? tg1[kind] : tg0[kind], 16, &va, 0);
            *leaf = LEAF_PA | 3 | AF;
            cpu.pstate_extra = 0;
            HvWalk walk;
            hv_mmu_walk(&cpu, va, HV_ACC_READ, 1, &walk);
            assert(!walk.fsc);
            for (unsigned round = 0; round < 6; round++) {
#ifdef HV_MMU_COMPARE
                for (unsigned version = 0; version < 2; version++) {
                int baseline = version ^ (round & 1);
                void (*walk_fn)(HvCpu *, uint64_t, HvAccess, int, HvWalk *) =
                    baseline ? hv_mmu_walk_baseline : hv_mmu_walk;
                for (unsigned i = 0; i < 1000; i++) walk_fn(&cpu, va, HV_ACC_READ, 1, &walk);
#else
                void (*walk_fn)(HvCpu *, uint64_t, HvAccess, int, HvWalk *) = hv_mmu_walk;
#endif
                struct timespec start, end;
                uint64_t checksum = 0;
                assert(!clock_gettime(CLOCK_MONOTONIC, &start));
                for (unsigned i = 0; i < 400000; i++) {
                    walk_fn(&cpu, va + (i & 0xffc), HV_ACC_READ, 1, &walk);
                    assert(!walk.fsc);
                    checksum += walk.pa;
                }
                assert(!clock_gettime(CLOCK_MONOTONIC, &end));
                double ms = (end.tv_sec - start.tv_sec) * 1000.0 + (end.tv_nsec - start.tv_nsec) / 1000000.0;
#ifdef HV_MMU_COMPARE
                printf("version=%s ", baseline ? "baseline" : "current");
#endif
                printf("BENCH walks hi=%u granule=%u round=%u count=400000 ms=%.3f checksum=%llx\n",
                    hi, 4096u << (kind * 2), round, ms, (unsigned long long)checksum);
                checks++;
#ifdef HV_MMU_COMPARE
                }
#endif
            }
        }
}

static void ram_layout_tests(void) {
    uint64_t va;
    uint64_t *leaf = fixture(0, 0, 16, &va, 0);
    *leaf = LEAF_PA | 3 | AF;
    cpu.pstate_extra = 0;
    HvWalk expected, actual;
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 1, &expected);
    assert(!expected.fsc);
    HvRam *main = machine.main_ram;
    assert(main == &machine.ram[1] && machine.walk_ram == main);
    assert(!hv_machine_add_ram(&machine, PT_PA + 4096, 4096, firmware, 1));
    assert(!machine.walk_ram);
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 1, &actual);
    assert(!actual.fsc && actual.pa == expected.pa); /* earlier RAM still wins */
    /* Reverse priority using an existing firmware region, then refresh setup.
       The descriptor lookup must now see firmware, not a cached main-RAM view. */
    uint64_t root = cpu.ttbr0_el1;
    machine.ram[0].pa = root;
    assert(!hv_machine_add_ram(&machine, PT_PA + PT_SIZE, 4096, firmware, 1));
    assert(!machine.walk_ram);
    hv_mmu_walk(&cpu, va, HV_ACC_READ, 1, &actual);
    assert(actual.fsc == HV_FSC_TRANSLATION(0));
    checks += 3;
    puts("PASS: main RAM overlap disables shortcut and preserves first-match descriptor priority");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(argc <= 2);
    assert(!hv_machine_init(&machine, 1u << 20));
    tables = aligned_alloc(65536, PT_SIZE);
    assert(tables);
    assert(!hv_machine_add_ram(&machine, 0, 4096, firmware, 1));
    assert(!hv_machine_add_ram(&machine, PT_PA, PT_SIZE, tables, 0));
    assert(machine.walk_ram == machine.main_ram);
    hv_cpu_reset(&cpu, &machine);
    FILE *output = argc == 2 ? fopen(argv[1], "wb") : NULL;
    assert(argc < 2 || output);
    controls_test(output);
    if (output) assert(!fclose(output));
    live_state_tests();
    benchmark();
    ram_layout_tests();
    printf("PASS: %u MMU geometry checks\n", checks);
    hv_machine_free(&machine);
    free(tables);
    return 0;
}
