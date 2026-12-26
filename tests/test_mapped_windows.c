#include "machine.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

enum { WINDOW_COUNT = 257, WINDOW_BYTES = 4096 };
static _Alignas(16384) uint8_t backing[WINDOW_COUNT][WINDOW_BYTES];
static const uint64_t base = 0xfc00000000ull;
static atomic_int reading, reader_failed, reader_ready;

static void *read_windows(void *opaque) {
    HvMachine *machine = opaque;
    unsigned index = 0;
    while (atomic_load(&reading)) {
        uint64_t address = base + (uint64_t)index * WINDOW_BYTES * 2;
        HvWindow window;
        if (hv_window_lookup(machine, address, &window) &&
            (window.pa != address || window.size != WINDOW_BYTES ||
             window.host != backing[index]))
            atomic_store(&reader_failed, 1);
        atomic_store(&reader_ready, 1);
        index = (index + 17) % WINDOW_COUNT;
    }
    return NULL;
}

int test_mapped_windows(HvMachine *machine) {
    int failures = 0;
    pthread_t reader;
    atomic_store(&reading, 1);
    atomic_store(&reader_failed, 0);
    atomic_store(&reader_ready, 0);
    if (pthread_create(&reader, NULL, read_windows, machine)) return 1;
    while (!atomic_load(&reader_ready)) sched_yield();
    for (unsigned index = 0; index < WINDOW_COUNT; index++)
        failures += hv_machine_map_window(machine,
            base + (uint64_t)index * WINDOW_BYTES * 2, backing[index], WINDOW_BYTES) != 0;
    failures += machine->nwindows != WINDOW_COUNT;
    for (unsigned index = 0; index < WINDOW_COUNT; index++) {
        uint64_t address = base + (uint64_t)index * WINDOW_BYTES * 2;
        HvWindow *window = hv_window_of(machine, address + WINDOW_BYTES - 1);
        failures += !window || window->host != backing[index];
        failures += hv_phys_ptr(machine, address, WINDOW_BYTES) != backing[index];
    }
    failures += hv_machine_map_window(machine, base, backing[0], WINDOW_BYTES) != -1;
    failures += hv_machine_map_window(machine, UINT64_MAX - 10, backing[0], WINDOW_BYTES) != -1;
    for (unsigned index = 0; index < WINDOW_COUNT; index += 2)
        hv_machine_unmap_window(machine, base + (uint64_t)index * WINDOW_BYTES * 2);
    for (unsigned index = 0; index < WINDOW_COUNT; index++) {
        HvWindow *window = hv_window_of(machine, base + (uint64_t)index * WINDOW_BYTES * 2);
        failures += index % 2 ? !window || window->host != backing[index] : window != NULL;
    }
    for (unsigned index = 0; index < WINDOW_COUNT; index += 2)
        failures += hv_machine_map_window(machine,
            base + (uint64_t)index * WINDOW_BYTES * 2, backing[index], WINDOW_BYTES) != 0;
    atomic_store(&reading, 0);
    failures += pthread_join(reader, NULL) != 0;
    failures += atomic_load(&reader_failed) != 0;
    for (unsigned index = 0; index < WINDOW_COUNT; index++)
        hv_machine_unmap_window(machine, base + (uint64_t)index * WINDOW_BYTES * 2);
    failures += machine->nwindows != 0;
    printf("%s: 257 real mapped windows grow, remain consistent during reads, and release\n",
           failures ? "FAIL" : "PASS");
    return failures;
}
