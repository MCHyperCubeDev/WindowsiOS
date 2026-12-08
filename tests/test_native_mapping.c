#include "android_cpu.h"
#include "dispatch.h"
#include "platform.h"
#include "translate.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CODE_PA = 0x10000, DATA_PA = 0x20000, CODE_WORDS = 4096 };
static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint32_t code_page[CODE_WORDS];
static _Alignas(16384) uint8_t data_page[16384];
static unsigned checks;
static uint64_t random_state = 0x853c49e6748fea9bull;

typedef struct {
    uint64_t x[31], sp, pc, nzcv, fpcr, fpsr, esr, elr;
    __uint128_t vectors[32];
    unsigned el, spsel;
    int reason;
} Result;

static uint64_t next_random(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static void run(const uint32_t *program, unsigned count, int enabled, unsigned stop,
                int chain, Result *result) {
    hv_flush_blocks(&machine);
    hv_knob[HV_K_NATIVE_MAP] = enabled;
    memcpy(code_page, program, count * sizeof *program);
    hv_cpu_reset(&cpu, &machine);
    cpu.pc = CODE_PA;
    cpu.el = cpu.spsel = 1;
    cpu.cpacr_el1 = 3u << 20;
    cpu.sp = cpu.sp_el1 = DATA_PA + 4096;
    cpu.vbar_el1 = 0x30000;
    cpu.tpidr_el0 = 0x123456789abcdef0ull;
    cpu.nzcv = 0xa0000000;
    for (unsigned reg = 0; reg < 31; reg++)
        cpu.x[reg] = 0x9e3779b97f4a7c15ull * (reg + 1);
    for (unsigned reg = 0; reg < 32; reg++)
        cpu.v[reg] = ((__uint128_t)(0x12340000 + reg) << 64) | (0xaabbcc00 + reg);
    machine.chain = chain;
    machine.stop_pc = CODE_PA + (stop ? stop : count) * 4;
    machine.stop_pc2 = 0x30200;
    memset(result, 0, sizeof *result);
    result->reason = hv_run(&cpu);
    memcpy(result->x, cpu.x, sizeof result->x);
    memcpy(result->vectors, cpu.v, sizeof result->vectors);
    result->sp = cpu.sp;
    result->pc = cpu.pc;
    result->nzcv = cpu.nzcv;
    result->fpcr = cpu.fpcr;
    result->fpsr = cpu.fpsr;
    result->esr = cpu.esr_el1;
    result->elr = cpu.elr_el1;
    result->el = cpu.el;
    result->spsel = cpu.spsel;
}

static void compare(const char *name, const uint32_t *program, unsigned count, unsigned stop) {
    static Result baseline, mapped;
    for (int chain = 0; chain < 2; chain++) {
        run(program, count, 0, stop, chain, &baseline);
        run(program, count, 1, stop, chain, &mapped);
        if (memcmp(&baseline, &mapped, sizeof baseline)) {
            fprintf(stderr, "FAIL %s count=%u chain=%d pc=%llx/%llx\n", name, count, chain,
                (unsigned long long)baseline.pc, (unsigned long long)mapped.pc);
            for (unsigned reg = 0; reg < 31; reg++)
                if (baseline.x[reg] != mapped.x[reg])
                    fprintf(stderr, "x%u: %llx/%llx\n", reg,
                        (unsigned long long)baseline.x[reg], (unsigned long long)mapped.x[reg]);
            fprintf(stderr, "nzcv=%llx/%llx sp=%llx/%llx esr=%llx/%llx elr=%llx/%llx fp=%llx/%llx reason=%d/%d\n",
                (unsigned long long)baseline.nzcv, (unsigned long long)mapped.nzcv,
                (unsigned long long)baseline.sp, (unsigned long long)mapped.sp,
                (unsigned long long)baseline.esr, (unsigned long long)mapped.esr,
                (unsigned long long)baseline.elr, (unsigned long long)mapped.elr,
                (unsigned long long)baseline.fpsr, (unsigned long long)mapped.fpsr,
                baseline.reason, mapped.reason);
            for (unsigned index = 0; index < count; index++)
                fprintf(stderr, "%u: %08x\n", index, program[index]);
            for (unsigned offset = 0; offset < sizeof baseline; offset++)
                if (((uint8_t *)&baseline)[offset] != ((uint8_t *)&mapped)[offset])
                    fprintf(stderr, "byte %u: %02x/%02x\n", offset,
                        ((uint8_t *)&baseline)[offset], ((uint8_t *)&mapped)[offset]);
            abort();
        }
        checks++;
    }
}

static void random_programs(void) {
    const unsigned preferred[] = {6, 7, 15, 18, 28};
    uint32_t program[48];
    for (unsigned fixture = 0; fixture < 800; fixture++) {
        unsigned count = 2 + (unsigned)(next_random() % 40);
        for (unsigned index = 0; index < count; index++) {
            unsigned rd = (unsigned)(next_random() & 31);
            unsigned rn = (unsigned)(next_random() & 31);
            unsigned rm = (unsigned)(next_random() & 31);
            unsigned ra = (unsigned)(next_random() & 31);
            if (index % 3 == 0) rd = preferred[next_random() % 5];
            unsigned variant = (unsigned)(next_random() % 12);
            uint32_t wide = (uint32_t)(next_random() & 1) << 31;
            switch (variant) {
            case 0:
                program[index] = wide | 0x11000000u | (uint32_t)(next_random() & 4095) << 10 | rn << 5 | rd;
                break;
            case 1:
                program[index] = wide | 0x6b000000u | rm << 16 | rn << 5 | rd;
                break;
            case 2:
                program[index] = wide | 0x0b000000u | rm << 16 | rn << 5 | rd;
                break;
            case 3:
                program[index] = wide | 0x4a000000u | rm << 16 | rn << 5 | rd;
                break;
            case 4:
                program[index] = wide | 0x1b000000u | rm << 16 | ra << 10 | rn << 5 | rd;
                break;
            case 5:
                program[index] = wide | 0x72800000u | (uint32_t)(next_random() & 65535) << 5 | rd;
                break;
            case 6:
                program[index] = 0xb3407c00u | rn << 5 | rd;
                break;
            case 7:
                program[index] = wide | 0x1a800000u | rm << 16 | (uint32_t)(next_random() & 15) << 12 | rn << 5 | rd;
                break;
            case 8:
                program[index] = wide | 0x3a400000u | rm << 16 | rn << 5 | 0;
                break;
            case 9:
                program[index] = wide | 0x1ac00800u | rm << 16 | rn << 5 | rd;
                break;
            case 10:
                program[index] = 0x910003ffu | (uint32_t)(next_random() & 15) << 10;
                break;
            default:
                program[index] = 0xd503201fu;
                break;
            }
        }
        compare("random integer mappings", program, count, 0);
    }
}

static void boundaries(void) {
    uint32_t program[160];
    for (unsigned index = 0; index < 160; index++) program[index] = 0x910004c6;
    compare("128-instruction region boundaries", program, 160, 0);
    compare("stop inside mapped region", program, 160, 17);
    compare("stop after old region boundary", program, 160, 67);
    for (unsigned index = 0; index < 64; index++) program[index] = 0x910004c6;
    for (unsigned index = 0; index < 31; index++)
        program[64 + index] = 0x91000400u | index << 5 | index;
    program[95] = 0x91000652; /* add x18,x18,#1 */
    compare("late register pressure commits earlier residency", program, 96, 0);
    const uint32_t exits[] = {0xd53bd047, 0xf94000e0, 0xd4200000, 0x14000001, 0x4f00e400};
    for (unsigned kind = 0; kind < sizeof exits / sizeof *exits; kind++) {
        for (unsigned index = 0; index < 12; index++) program[index] = 0x910004c6;
        program[12] = 0xaa0603e7;
        program[13] = exits[kind];
        program[14] = 0xaa0603f2;
        compare("commit before helper, fault, branch or SIMD", program, 15, 0);
    }
    for (unsigned index = 0; index < 31; index++)
        program[index] = 0x91000400u | index << 5 | index;
    program[31] = 0x910004c6;
    program[32] = 0x910004c6;
    compare("scratch pressure preserves all guest registers", program, 33, 0);
}

static atomic_int coverage_ready, coverage_start;

static void *compile_mapped_blocks(void *unused) {
    (void)unused;
    uint32_t program[8];
    for (unsigned i = 0; i < 8; i++) program[i] = 0x910004c6; /* add x6, x6, #1 */
    atomic_fetch_add(&coverage_ready, 1);
    while (!atomic_load(&coverage_start)) sched_yield();
    for (unsigned i = 0; i < 256; i++) {
        HvBlock block = {.va = CODE_PA, .pa = CODE_PA, .flags = HV_BLOCK_EL1 | HV_BLOCK_SPX};
        assert(!hv_translate_emit(&machine, &block, program, 8));
        assert(!hv_translate_place(&machine, &block));
    }
    return NULL;
}

static void parallel_coverage(void) {
    hv_flush_blocks(&machine);
    machine.chain = 0;
    machine.stats_interval = 0;
    machine.stop_pc = machine.stop_pc2 = ~0ull;
    hv_knob[HV_K_NATIVE_MAP] = 1;
    uint64_t runs = machine.perf_map_runs, insns = machine.perf_map_insns;
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; i++) assert(!pthread_create(&threads[i], NULL, compile_mapped_blocks, NULL));
    while (atomic_load(&coverage_ready) != 4) sched_yield();
    atomic_store(&coverage_start, 1);
    for (unsigned i = 0; i < 4; i++) assert(!pthread_join(threads[i], NULL));
    assert(machine.perf_map_runs - runs == 1024 && machine.perf_map_insns - insns == 8192);
    puts("PASS: four parallel translators retain exact mapping coverage for 1024 blocks");
}

static void benchmark(void) {
    uint32_t program[98];
    for (unsigned index = 0; index < 96; index++)
        program[index] = 0x91000400u | (index & 1 ? 18u : 6u) << 5 | (index & 1 ? 18u : 6u);
    program[96] = 0xf1000400;
    program[97] = 0x54000001u | ((uint32_t)(-97) & 0x7ffffu) << 5;
    uint64_t hot_words[2] = {0};
    for (int enabled = 0; enabled < 2; enabled++) {
        hv_flush_blocks(&machine);
        hv_knob[HV_K_NATIVE_MAP] = enabled;
        memcpy(code_page, program, sizeof program);
        hv_cpu_reset(&cpu, &machine);
        cpu.pc = CODE_PA;
        cpu.sp = cpu.sp_el1 = DATA_PA + 4096;
        cpu.x[0] = 300000;
        cpu.x[6] = cpu.x[18] = 0;
        machine.chain = 1;
        machine.stop_pc = CODE_PA + sizeof program;
        machine.stop_pc2 = ~0ull;
        machine.stats_interval = 3600;
        uint64_t before = machine.stats.words_inline, start = hv_host_counter();
        assert(hv_run(&cpu) == HV_EXIT_HALT && !cpu.x[0]);
        uint64_t elapsed = hv_host_counter() - start;
        assert(cpu.x[6] == 14400000 && cpu.x[18] == 14400000);
        hot_words[enabled] = machine.stats.words_inline - before;
        printf("BENCH map=%d time_ms=%.3f hot_words=%llu\n", enabled, elapsed / 24000.0,
            (unsigned long long)hot_words[enabled]);
    }
    assert(hot_words[1] < hot_words[0]);
    for (unsigned index = 0; index < 96; index++) code_page[index] = 0x910004c6;
    hv_flush_blocks(&machine);
    machine.stop_pc = machine.stop_pc2 = ~0ull;
    uint64_t before = machine.perf_map_runs;
    HvBlock block = {.va = CODE_PA, .pa = CODE_PA, .flags = HV_BLOCK_EL1 | HV_BLOCK_SPX};
    assert(!hv_translate_emit(&machine, &block, code_page, 96));
    uint32_t words = hv_translate_last_words();
    assert(!hv_translate_place(&machine, &block));
    assert(machine.perf_map_runs - before == 1);
    printf("PASS: 96 integer instructions use one resident register interval, %u hot words\n", words);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    char error[256];
    assert(!hv_android_cpu_check(error, sizeof error));
    assert(!hv_machine_init(&machine, 32u << 20));
    assert(!hv_machine_add_ram(&machine, CODE_PA, sizeof code_page, code_page, 1));
    assert(!hv_machine_add_ram(&machine, DATA_PA, sizeof data_page, data_page, 0));
    for (int flat = 0; flat <= 1; flat++) {
        hv_knob[HV_K_TEST2] = flat;
        random_programs();
        boundaries();
    }
    hv_knob[HV_K_TEST2] = 0;
    benchmark();
    parallel_coverage();
    printf("PASS: %u native-mapping differential checks, flags, SP, helpers and precise faults\n", checks);
    hv_machine_free(&machine);
    return 0;
}
