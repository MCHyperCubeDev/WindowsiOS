#ifndef HV_DESKTOP_FRAME_CLOCK_H
#define HV_DESKTOP_FRAME_CLOCK_H
#include <stdint.h>

/* Keep the fractional QPC ticks: 120 Hz is not an integer millisecond period. */
typedef struct HvFrameClock {
    uint64_t frequency, next, remainder;
    uint32_t numerator, denominator;
} HvFrameClock;

static inline int hv_frame_clock_init(HvFrameClock *clock, uint64_t frequency,
                                      uint32_t numerator, uint32_t denominator, uint64_t now) {
    if (!frequency || !numerator || !denominator ||
        frequency > UINT64_MAX / denominator ||
        frequency * denominator < numerator) return -1;
    *clock = (HvFrameClock){frequency, now, 0, numerator, denominator};
    return 0;
}

static inline uint64_t hv_frame_clock_advance(HvFrameClock *clock, uint64_t now) {
    uint64_t period = clock->frequency * clock->denominator;
    /* After a pause/drop, start from now instead of submitting a catch-up burst. */
    if (now > clock->next && now - clock->next > period / clock->numerator + 1) {
        clock->next = now;
        clock->remainder = 0;
    }
    clock->next += period / clock->numerator;
    clock->remainder += period % clock->numerator;
    if (clock->remainder >= clock->numerator) {
        clock->next++;
        clock->remainder -= clock->numerator;
    }
    return clock->next;
}
#endif
