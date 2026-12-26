package org.windowsios.android;

final class FramePacer {
    static final int REFRESH_RATE_HZ = 120;
    private static final long PERIOD_NS = 1_000_000_000L / REFRESH_RATE_HZ;
    private long deadline;

    FramePacer(long now) {
        deadline = now;
    }

    void reset(long now) { deadline = now; }

    long delay(long now) {
        deadline += PERIOD_NS;
        if (deadline < now) deadline = now;
        return deadline - now;
    }
}
