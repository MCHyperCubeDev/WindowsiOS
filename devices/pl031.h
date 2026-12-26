#ifndef HENGEVM_PL031_H
#define HENGEVM_PL031_H

#include <stdint.h>

#include "gicv3.h"

#define HV_PL031_HOST_TIME_ID_REGISTER 0x20
#define HV_PL031_HOST_TIMEZONE_REGISTER 0x24
#define HV_PL031_HOST_TIME_ID 0x5749544dU

typedef struct HvPl031 {
    HvGic *gic;
    int intid;
    uint32_t mr, imsc, ris;
} HvPl031;

HvPl031 *hv_pl031_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid);
/* Raises the alarm interrupt when the match time has come. */
void hv_pl031_tick(HvPl031 *r);

#endif
