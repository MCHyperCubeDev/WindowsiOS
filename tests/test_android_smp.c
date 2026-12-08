#define _GNU_SOURCE
#include "android_cpu.h"
#include "dispatch.h"
#include "exception.h"
#include "jit_profile.h"
#include <assert.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { BASE = 0x10000, BLOCKS = 4096, BYTES = BLOCKS * 16 };
static HvMachine machine;
static HvCpu cpus[4];
static _Alignas(16384) uint32_t program[BYTES / 4];
static atomic_int ready, start;
static unsigned workers, passes;
static int bind_cores;

typedef struct {
    uint64_t cpu_ticks;
    int failed;
} Result;
static Result results[4];

static void *worker(void *opaque) {
    unsigned index = (unsigned)(uintptr_t)opaque;
    HvCpu *cpu = &cpus[index];
    if (bind_cores) hv_android_prepare_cpu_thread((int)workers, index);
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&start)) sched_yield();
    struct timespec before, after;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &before);
    for (unsigned pass = 0; pass < passes; pass++) {
        cpu->pc = BASE;
        cpu->x[0] = 0;
        if (hv_run(cpu) != HV_EXIT_HALT || cpu->x[0] != BLOCKS) results[index].failed = 1;
    }
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &after);
    results[index].cpu_ticks = (uint64_t)(after.tv_sec - before.tv_sec) * 1000000000ull +
        after.tv_nsec - before.tv_nsec;
    return NULL;
}

static void run_case(unsigned count, unsigned repeats, const char *name) {
    workers = count;
    passes = repeats;
    atomic_store(&ready, 0);
    atomic_store(&start, 0);
    memset(results, 0, sizeof results);
    hv_flush_blocks(&machine);
    for (unsigned i = 0; i < count; i++) {
        hv_cpu_reset_index(&cpus[i], &machine, i);
        cpus[i].sp = 0x80000 + i * 0x1000;
        cpus[i].x[16] = 0x1234;
        cpus[i].x[17] = 0x5678;
    }
    uint64_t translations = machine.stats.translations, before_blocks[4];
    for (unsigned i = 0; i < count; i++) before_blocks[i] = hv_run_stats(&cpus[i])->blocks;
    pthread_t threads[4];
    for (unsigned i = 0; i < count; i++)
        assert(!pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i));
    while (atomic_load(&ready) < (int)count) sched_yield();
    uint64_t before = hv_host_counter();
    atomic_store(&start, 1);
    uint64_t cpu_ns = 0, dispatches = 0;
    for (unsigned i = 0; i < count; i++) {
        assert(!pthread_join(threads[i], NULL));
        assert(!results[i].failed && cpus[i].x[16] == 0x1234 && cpus[i].x[17] == 0x5678);
        cpu_ns += results[i].cpu_ticks;
#ifndef HV_SMP_REFERENCE
        uint64_t blocks = hv_run_stats(&cpus[i])->blocks - before_blocks[i];
        assert(blocks == (uint64_t)BLOCKS * repeats);
        dispatches += blocks;
#endif
    }
    uint64_t elapsed = hv_host_counter() - before;
    assert(machine.stats.translations - translations == BLOCKS);
    for (unsigned i = 0; i < sizeof machine.translating / sizeof machine.translating[0]; i++)
        assert(!machine.translating[i].busy);
    printf("case=%s vcpus=%u passes=%u wall_ms=%.3f cpu_ms=%.3f translations=%llu dispatches=%llu\n",
        name, count, repeats, (double)elapsed / 24000, (double)cpu_ns / 1e6,
        (unsigned long long)(machine.stats.translations - translations), (unsigned long long)dispatches);
}

static void *run_stalled(void *opaque) {
    return (void *)(intptr_t)hv_run(opaque);
}

static void claim_preemption_test(void) {
    hv_flush_blocks(&machine);
    hv_cpu_reset(&cpus[0], &machine);
    cpus[0].pc = BASE;
    uint32_t hash = hv_block_hash(BASE, BASE, HV_BLOCK_EL1 | HV_BLOCK_SPX | HV_BLOCK_FPOFF);
    unsigned stripes = sizeof machine.translating / sizeof machine.translating[0];
    uint8_t *claim = &machine.translating[hash % stripes].busy;
    __atomic_store_n(claim, 1, __ATOMIC_RELEASE);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, run_stalled, &cpus[0]));
    uint64_t deadline = hv_host_counter() + 24000000;
    while (!__atomic_load_n(&cpus[0].pc_state->active, __ATOMIC_ACQUIRE) && hv_host_counter() < deadline)
        sched_yield();
    assert(__atomic_load_n(&cpus[0].pc_state->active, __ATOMIC_ACQUIRE));
    uint64_t request = hv_cpu_post(&cpus[0], HV_REQ_TLB_ALL);
    while (__atomic_load_n(&cpus[0].pc_state->ack_seq, __ATOMIC_ACQUIRE) < request &&
           hv_host_counter() < deadline) sched_yield();
    assert(__atomic_load_n(&cpus[0].pc_state->ack_seq, __ATOMIC_ACQUIRE) >= request);
    __atomic_store_n(&machine.pause_requested, 1, __ATOMIC_RELEASE);
    hv_cpu_wake(&cpus[0]);
    void *result;
    assert(!pthread_join(thread, &result));
    assert((intptr_t)result == HV_EXIT_PAUSE && __atomic_load_n(claim, __ATOMIC_ACQUIRE));
    __atomic_store_n(claim, 0, __ATOMIC_RELEASE);
    machine.pause_requested = 0;
    puts("PASS: blocked cold translation services remote TLB invalidation and pause");
}

static void *ack_sync_request(void *opaque) {
    HvCpu *target = opaque;
    hv_self = target;
    while (__atomic_load_n(&cpus[0].pc_state->tlb_live, __ATOMIC_SEQ_CST))
        sched_yield();
    hv_cpu_process_requests(target);
    hv_self = NULL;
    return NULL;
}

static void sync_request_test(void) {
    for (unsigned i = 0; i < 2; i++) hv_cpu_reset_index(&cpus[i], &machine, i);
    HvPerCpu *self = cpus[0].pc_state, *target = cpus[1].pc_state;
    uint64_t request = hv_cpu_post(&cpus[1], HV_REQ_TLB_ALL);
    hv_cpu_process_requests(&cpus[1]);
    __atomic_store_n(&self->tlb_live, 0, __ATOMIC_SEQ_CST);
    hv_cpu_sync(&cpus[0], &cpus[1], request);
    assert(!__atomic_load_n(&self->tlb_live, __ATOMIC_SEQ_CST));
    assert(!self->perf.sync_waits);

    __atomic_store_n(&self->tlb_live, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&target->tlb_live, 0, __ATOMIC_SEQ_CST);
    request = hv_cpu_post(&cpus[1], HV_REQ_TLB_ALL);
    hv_cpu_sync(&cpus[0], &cpus[1], request);
    assert(__atomic_load_n(&self->tlb_live, __ATOMIC_SEQ_CST));
    assert(__atomic_load_n(&target->ack_seq, __ATOMIC_ACQUIRE) < request);
    assert(!self->perf.sync_waits);
    __atomic_store_n(&target->tlb_live, 1, __ATOMIC_SEQ_CST);
    hv_cpu_process_requests(&cpus[1]);
    assert(__atomic_load_n(&target->ack_seq, __ATOMIC_ACQUIRE) == request);

    request = hv_cpu_post(&cpus[1], HV_REQ_TLB_ALL);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, ack_sync_request, &cpus[1]));
    hv_cpu_sync(&cpus[0], &cpus[1], request);
    assert(!pthread_join(thread, NULL));
    assert(__atomic_load_n(&target->ack_seq, __ATOMIC_ACQUIRE) == request);
    assert(__atomic_load_n(&self->tlb_live, __ATOMIC_SEQ_CST));
    assert(self->perf.sync_waits == 1);
    __atomic_store_n(&self->tlb_live, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&target->tlb_live, 0, __ATOMIC_SEQ_CST);
    puts("PASS: TLB sync preserves parked CPUs and waits for a live target to acknowledge");
}

static void queued_tlbi_test(void) {
    hv_cpu_reset_index(&cpus[1], &machine, 1);
    HvCpu *cpu = &cpus[1];
    HvPerCpu *p = cpu->pc_state;
    uint64_t seq = 0;
    for (unsigned i = 0; i < 1000; i++)
        seq = hv_cpu_post_tlbi(cpu, 0, 8, 3, 1, 0x12345);
    assert(p->nreq == 1 && !(p->req_flags & HV_REQ_TLB_ALL));
    assert(__atomic_load_n(&p->ack_seq, __ATOMIC_ACQUIRE) < seq);
    hv_cpu_process_requests(cpu);
    assert(p->nreq == 0 && __atomic_load_n(&p->ack_seq, __ATOMIC_ACQUIRE) == seq);
    /* A new request after the copied batch must remain pending. */
    uint64_t next = hv_cpu_post_tlbi(cpu, 0, 8, 3, 1, 0x12345);
    assert(next > seq && p->nreq == 1 && p->ack_seq == seq);
    hv_cpu_process_requests(cpu);
    for (unsigned i = 0; i < 1000; i++)
        seq = hv_cpu_post_tlbi(cpu, 0, 8, 3, 1, 0x1000 + i);
    assert(p->req_flags & HV_REQ_TLB_ALL);
    assert(!p->nreq);
    hv_cpu_process_requests(cpu);
    assert(!p->nreq && !p->req_flags && p->ack_seq == seq);
    puts("PASS: 1000 queued duplicate TLBIs merge without full flush; distinct overflow and sequence acknowledgements remain exact");
}

typedef struct { HvCpu *target; unsigned mode; uint64_t own_request; } DelayedAck;

static void delay_ns(long ns) {
    struct timespec delay = {0, ns};
    while (nanosleep(&delay, &delay)) {}
}

static void *delayed_ack(void *opaque) {
    DelayedAck *work = opaque;
    while (__atomic_load_n(&cpus[0].pc_state->tlb_live, __ATOMIC_SEQ_CST)) sched_yield();
    delay_ns(25000000);
    if (work->mode == 2) {
        work->own_request = hv_cpu_post(&cpus[0], HV_REQ_TLB_ALL);
        while (__atomic_load_n(&cpus[0].pc_state->ack_seq, __ATOMIC_ACQUIRE) < work->own_request)
            sched_yield();
    }
    if (work->mode == 1) __atomic_store_n(&work->target->pc_state->tlb_live, 0, __ATOMIC_SEQ_CST);
    else hv_cpu_process_requests(work->target);
    return NULL;
}

static uint64_t clock_ns(clockid_t clock) {
    struct timespec now;
    assert(!clock_gettime(clock, &now));
    return (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
}

static void delayed_sync_tests(void) {
    for (unsigned all = 0; all < 2; all++)
        for (unsigned mode = 0; mode < 4; mode++) {
            for (unsigned i = 0; i < 3; i++) hv_cpu_reset_index(&cpus[i], &machine, i);
            HvPerCpu *self = cpus[0].pc_state, *target = cpus[1].pc_state;
            __atomic_store_n(&self->tlb_live, 1, __ATOMIC_SEQ_CST);
            __atomic_store_n(&target->tlb_live, 1, __ATOMIC_SEQ_CST);
            __atomic_store_n(&cpus[2].pc_state->tlb_live, 0, __ATOMIC_SEQ_CST);
            if (mode == 3) {
                /* FUTEX_WAIT observes low 32 bits, while completion compares all 64. */
                __atomic_store_n(&target->ack_seq, 0xffffffffull, __ATOMIC_SEQ_CST);
                __atomic_store_n(&target->req_seq, 0xffffffffull, __ATOMIC_SEQ_CST);
            }
            uint64_t seq[HV_MAX_CPUS] = {0};
            seq[1] = hv_cpu_post(&cpus[1], HV_REQ_TLB_ALL);
            if (all) seq[2] = hv_cpu_post(&cpus[2], HV_REQ_TLB_ALL); /* parked, not acknowledged */
            uint64_t sleeps = self->perf.sync_sleeps;
            pthread_t thread;
            DelayedAck work = {&cpus[1], mode, 0};
            assert(!pthread_create(&thread, NULL, delayed_ack, &work));
            uint64_t wall = clock_ns(CLOCK_MONOTONIC), thread_cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID);
            if (all) hv_cpu_sync_all(&cpus[0], seq);
            else hv_cpu_sync(&cpus[0], &cpus[1], seq[1]);
            thread_cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID) - thread_cpu;
            wall = clock_ns(CLOCK_MONOTONIC) - wall;
            assert(!pthread_join(thread, NULL));
            assert(__atomic_load_n(&self->tlb_live, __ATOMIC_SEQ_CST));
            if (mode == 1) assert(target->ack_seq < seq[1] && !target->tlb_live);
            else assert(target->ack_seq == seq[1]);
            if (mode == 2) assert(work.own_request && self->ack_seq >= work.own_request);
            if (all) assert(cpus[2].pc_state->ack_seq < seq[2]);
#ifndef HV_SYNC_SPIN_BASELINE
            assert(self->perf.sync_sleeps > sleeps && !target->sync_waiters);
#endif
            printf("BENCH delayed_sync all=%u mode=%u wall_ms=%.3f thread_cpu_ms=%.3f sleeps=%llu\n",
                all, mode, wall / 1e6, thread_cpu / 1e6, (unsigned long long)(self->perf.sync_sleeps - sleeps));
            __atomic_store_n(&target->tlb_live, 0, __ATOMIC_SEQ_CST);
            hv_cpu_process_requests(&cpus[1]);
            hv_cpu_process_requests(&cpus[2]);
            __atomic_store_n(&self->tlb_live, 0, __ATOMIC_SEQ_CST);
        }
    puts("PASS: bounded TLB waits preserve acknowledgements, parked peers, incoming requests and 64-bit sequence wrap");
}

typedef struct { HvCpu *self, *target; uint64_t seq; unsigned all; } SyncWaiter;

static void *sync_waiter(void *opaque) {
    SyncWaiter *work = opaque;
    if (work->all) {
        uint64_t seq[HV_MAX_CPUS] = {0};
        seq[work->target->index] = work->seq;
        hv_cpu_sync_all(work->self, seq);
    } else hv_cpu_sync(work->self, work->target, work->seq);
    assert(__atomic_load_n(&work->target->pc_state->ack_seq, __ATOMIC_ACQUIRE) >= work->seq);
    assert(work->self->pc_state->tlb_live);
    return NULL;
}

static void multiple_waiters_test(void) {
    for (unsigned i = 0; i < 3; i++) {
        hv_cpu_reset_index(&cpus[i], &machine, i);
        __atomic_store_n(&cpus[i].pc_state->tlb_live, 1, __ATOMIC_SEQ_CST);
    }
    uint64_t seq = hv_cpu_post(&cpus[1], HV_REQ_TLB_ALL);
    SyncWaiter work[] = {{&cpus[0], &cpus[1], seq, 0}, {&cpus[2], &cpus[1], seq, 1}};
    pthread_t threads[2];
    for (unsigned i = 0; i < 2; i++) assert(!pthread_create(&threads[i], NULL, sync_waiter, &work[i]));
    uint64_t deadline = clock_ns(CLOCK_MONOTONIC) + 1000000000ull;
#ifndef HV_SYNC_SPIN_BASELINE
    while (__atomic_load_n(&cpus[1].pc_state->sync_waiters, __ATOMIC_SEQ_CST) < 2 &&
        clock_ns(CLOCK_MONOTONIC) < deadline) sched_yield();
    assert(__atomic_load_n(&cpus[1].pc_state->sync_waiters, __ATOMIC_SEQ_CST) == 2);
#else
    while ((cpus[0].pc_state->tlb_live || cpus[2].pc_state->tlb_live) &&
        clock_ns(CLOCK_MONOTONIC) < deadline) sched_yield();
#endif
    hv_cpu_process_requests(&cpus[1]);
    for (unsigned i = 0; i < 2; i++) assert(!pthread_join(threads[i], NULL));
    assert(!cpus[1].pc_state->sync_waiters);
    for (unsigned i = 0; i < 3; i++) __atomic_store_n(&cpus[i].pc_state->tlb_live, 0, __ATOMIC_SEQ_CST);
    puts("PASS: one published acknowledgement wakes single-target and all-target waiters");
}

int main(int argc, char **argv) {
    alarm(90);
    setvbuf(stdout, NULL, _IONBF, 0);
    bind_cores = argc > 1 && !strcmp(argv[1], "--affinity");
    char error[256];
    if (hv_android_cpu_check(error, sizeof error)) { puts(error); return 1; }
    assert(!hv_machine_init(&machine, 32u << 20));
    if (argc > 1 && !strcmp(argv[1], "--sync-only")) {
        sync_request_test();
        queued_tlbi_test();
        delayed_sync_tests();
        multiple_waiters_test();
        hv_machine_free(&machine);
        alarm(0);
        return 0;
    }
    assert(!hv_machine_add_ram(&machine, BASE, sizeof program, program, 1));
    machine.chain = 0; /* Stress dispatcher and cold publication, independently of chained loops. */
    machine.stop_pc = BASE + BYTES;
    for (unsigned i = 0; i < BLOCKS; i++) {
        uint32_t next = BASE + (i + 1) * 16;
        program[4 * i] = 0x91000400; /* add x0, x0, #1 */
        program[4 * i + 1] = 0xd2800001 | (next & 0xffff) << 5;
        program[4 * i + 2] = 0xf2a00001 | (next >> 16) << 5;
        program[4 * i + 3] = 0xd61f0020; /* br x1 */
    }
    for (unsigned round = 0; round < 3; round++) {
        run_case(1, 1, "cold");
        run_case(4, 1, "cold");
        run_case(1, 32, "dispatch");
        run_case(4, 32, "dispatch");
    }
#ifndef HV_SMP_REFERENCE
    for (unsigned i = 0; i < 4; i++) {
        HvStats *stats = hv_run_stats(&cpus[i]);
        for (unsigned j = 0; j < 4; j++) if (i != j) assert(stats != hv_run_stats(&cpus[j]));
        uint64_t exceptions = stats->exceptions;
        cpus[i].vbar_el1 = 0x20000;
        hv_take_exception(&cpus[i], HV_EXC_SYNC, 0, 0, 0, BASE + 4 * i);
        assert(stats->exceptions == exceptions + 1);
        assert(stats->elchg[(stats->nelchg - 1) & 15].from == BASE + 4 * i);
    }
    puts("PASS: per-vCPU dispatch counters, exception traces and cold translation ownership");
#endif
    claim_preemption_test();
    sync_request_test();
    queued_tlbi_test();
    delayed_sync_tests();
    multiple_waiters_test();
    assert(machine.jit_profile && machine.jit_profile->sampled && machine.jit_profile->after_flush);
    assert(machine.jit_profile->repeats >= machine.jit_profile->after_flush);
    assert(!machine.stats.flush_full); /* These resets were requested by tests, not capacity pressure. */
    puts("PASS: automatic JIT sampling survives cache resets and parallel publication without mislabeling capacity pressure");
    hv_machine_free(&machine);
    alarm(0);
    return 0;
}
