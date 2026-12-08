#include "pl031.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static time_t host_time = 1795651200;
static uint64_t (*read_register)(void *, uint64_t, unsigned);
static void (*write_register)(void *, uint64_t, uint64_t, unsigned);
static int irq_level;

time_t __wrap_time(time_t *result) {
    if (result) *result = host_time;
    return host_time;
}

int hv_machine_add_mmio(HvMachine *machine, uint64_t address, uint64_t size, void *opaque,
                       uint64_t (*read_callback)(void *, uint64_t, unsigned),
                       void (*write_callback)(void *, uint64_t, uint64_t, unsigned),
                       const char *name) {
    (void)machine; (void)address; (void)size; (void)opaque; (void)name;
    read_register = read_callback;
    write_register = write_callback;
    return 0;
}

void hv_gicv3_set_irq(HvGic *gic, int interrupt, int level) {
    (void)gic; (void)interrupt;
    irq_level = level;
}

static void timezone_case(HvPl031 *clock, const char *zone, int minutes) {
    assert(!setenv("TZ", zone, 1));
    assert((int32_t)read_register(clock, HV_PL031_HOST_TIMEZONE_REGISTER, 4) == minutes);
    assert(read_register(clock, 0, 4) == (uint32_t)host_time);
    time_t local_epoch = host_time + minutes * 60;
    struct tm local, displayed;
    assert(localtime_r(&host_time, &local) && gmtime_r(&local_epoch, &displayed));
    assert(local.tm_year == displayed.tm_year && local.tm_yday == displayed.tm_yday &&
        local.tm_hour == displayed.tm_hour && local.tm_min == displayed.tm_min &&
        local.tm_sec == displayed.tm_sec);
}

int main(void) {
    static HvMachine machine;
    HvPl031 *clock = hv_pl031_create(&machine, NULL, 0, 34);
    assert(clock && read_register(clock, 0, 4) == (uint32_t)host_time);
    assert(read_register(clock, HV_PL031_HOST_TIME_ID_REGISTER, 4) == HV_PL031_HOST_TIME_ID);
    write_register(clock, 8, host_time + 28800, 4);
    assert(read_register(clock, 0, 4) == (uint32_t)host_time);
    write_register(clock, 8, 0, 4);
    write_register(clock, 8, UINT32_MAX, 4);
    assert(read_register(clock, 8, 4) == (uint32_t)host_time);
    host_time += 3 * 86400 + 17;
    assert(read_register(clock, 0, 4) == (uint32_t)host_time);
    host_time -= 3600;
    assert(read_register(clock, 0, 4) == (uint32_t)host_time);
    timezone_case(clock, "UTC0", 0);
    timezone_case(clock, "CST-8", 480);
    timezone_case(clock, "NPT-5:45", 345);
    timezone_case(clock, "NST3:30", -210);
    timezone_case(clock, "PST8PDT,M3.2.0,M11.1.0", -480);
    host_time = 1782864000;
    timezone_case(clock, "PST8PDT,M3.2.0,M11.1.0", -420);
    write_register(clock, 0x10, 1, 4);
    write_register(clock, 4, host_time + 5, 4);
    host_time += 5;
    hv_pl031_tick(clock);
    assert(irq_level == 1);
    write_register(clock, 0x1c, 1, 4);
    assert(irq_level == 0);
    free(clock);
    machine.protected_session = 1;
    clock = hv_pl031_create(&machine, NULL, 0, 34);
    assert(clock && read_register(clock, 0, 4) == (uint32_t)host_time);
    write_register(clock, 8, host_time - 7200, 4);
    assert(read_register(clock, 0, 4) == (uint32_t)host_time);
    free(clock);
    host_time = UINT32_MAX;
    clock = hv_pl031_create(&machine, NULL, 0, 34);
    assert(clock && read_register(clock, 0, 4) == UINT32_MAX);
    host_time = (time_t)UINT32_MAX + 1;
    assert(read_register(clock, 0, 4) == 0);
    free(clock);
    puts("PASS: RTC follows host clock corrections, elapsed time and cold boots; guest writes cannot desynchronize it");
    puts("PASS: host timezone changes, quarter/half-hour offsets, DST, protected mode, 32-bit wrap and alarm");
    return 0;
}
