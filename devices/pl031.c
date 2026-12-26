#include "pl031.h"

#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

static const uint8_t pl031_id[8] = {0x31, 0x10, 0x14, 0x00, 0x0d, 0xf0, 0x05, 0xb1};

static void update(HvPl031 *clock) {
    hv_gicv3_set_irq(clock->gic, clock->intid, (clock->ris & clock->imsc) != 0);
}

void hv_pl031_tick(HvPl031 *clock) {
    if (clock->mr && (uint32_t)time(NULL) >= clock->mr && !(clock->ris & 1)) {
        clock->ris |= 1;
        update(clock);
    }
}

static uint64_t pl031_read(void *opaque, uint64_t offset, unsigned size) {
    (void)size;
    HvPl031 *clock = opaque;
    switch (offset) {
    case 0x00:
    case 0x08: return (uint32_t)time(NULL);
    case 0x04: return clock->mr;
    case 0x0c: return 1;
    case 0x10: return clock->imsc;
    case 0x14: return clock->ris;
    case 0x18: return clock->ris & clock->imsc;
    case HV_PL031_HOST_TIME_ID_REGISTER: return HV_PL031_HOST_TIME_ID;
    case HV_PL031_HOST_TIMEZONE_REGISTER: {
#ifdef _WIN32
        TIME_ZONE_INFORMATION zone;
        DWORD status = GetTimeZoneInformation(&zone);
        if (status == TIME_ZONE_ID_INVALID) return 0;
        LONG bias = zone.Bias + (status == TIME_ZONE_ID_DAYLIGHT ? zone.DaylightBias :
                                 status == TIME_ZONE_ID_STANDARD ? zone.StandardBias : 0);
        return (uint32_t)(int32_t)-bias;
#else
        time_t now = time(NULL);
        struct tm local;
        tzset();
        if (!localtime_r(&now, &local)) return 0;
        return (uint32_t)(int32_t)(local.tm_gmtoff / 60);
#endif
    }
    default:
        if (offset >= 0xfe0 && offset < 0x1000) return pl031_id[(offset - 0xfe0) >> 2];
        return 0;
    }
}

static void pl031_write(void *opaque, uint64_t offset, uint64_t value, unsigned size) {
    (void)size;
    HvPl031 *clock = opaque;
    switch (offset) {
    case 0x04: clock->mr = (uint32_t)value; hv_pl031_tick(clock); break;
    case 0x10: clock->imsc = (uint32_t)value & 1; break;
    case 0x1c: clock->ris &= ~((uint32_t)value & 1); break;
    default: break;
    }
    update(clock);
}

HvPl031 *hv_pl031_create(HvMachine *machine, HvGic *gic, uint64_t address, int interrupt) {
    HvPl031 *clock = calloc(1, sizeof *clock);
    if (!clock) return NULL;
    clock->gic = gic;
    clock->intid = interrupt;
    if (hv_machine_add_mmio(machine, address, 0x1000, clock, pl031_read, pl031_write, "pl031")) {
        free(clock);
        return NULL;
    }
    return clock;
}
