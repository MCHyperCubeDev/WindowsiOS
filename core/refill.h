#ifndef HENGEVM_REFILL_H
#define HENGEVM_REFILL_H

/* Shared with host/enter.S: op[7:0] is helper/origin, then refill flags, then
   the distance back to the retry instruction, in 32-bit words. */
#ifdef __ANDROID__
#define HV_REFILL_FLAGS_BITS 12
#define HV_REFILL_RETRY_SHIFT 20
#else
#define HV_REFILL_FLAGS_BITS 11
#define HV_REFILL_RETRY_SHIFT 19
#endif
#define HV_REFILL_CROSS_OK 0x800

#endif
