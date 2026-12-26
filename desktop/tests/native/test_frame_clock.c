#include "frame_clock.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    HvFrameClock clock;
    assert(hv_frame_clock_init(&clock, 10000000, 120, 1, 0) == 0);
    uint64_t previous = 0;
    for (unsigned i = 1; i <= 120 * 3600; i++) {
        uint64_t next = hv_frame_clock_advance(&clock, previous);
        assert(next > previous);
        assert(next - previous == 83333 || next - previous == 83334);
        assert(next == (uint64_t)i * 10000000 / 120);
        previous = next;
    }
    assert(previous == 3600ull * 10000000);
    assert(hv_frame_clock_init(&clock, 10000000, 120000, 1001, 0) == 0);
    for (unsigned i = 1; i <= 120000; i++) {
        uint64_t next = hv_frame_clock_advance(&clock, clock.next);
        assert(next == (uint64_t)i * 10000000 * 1001 / 120000);
    }
    uint64_t resumed = hv_frame_clock_advance(&clock, 2000ull * 10000000);
    assert(resumed > 2000ull * 10000000);
    assert(resumed - 2000ull * 10000000 < 84000);
    assert(hv_frame_clock_init(&clock, 0, 120, 1, 0) == -1);
    assert(hv_frame_clock_init(&clock, 10000000, 0, 1, 0) == -1);
    assert(hv_frame_clock_init(&clock, UINT64_MAX, 120, 1001, 0) == -1);
    puts("120 Hz / 119.88 Hz: one-hour cadence, fractional ticks, pause and invalid inputs passed");
    return 0;
}
