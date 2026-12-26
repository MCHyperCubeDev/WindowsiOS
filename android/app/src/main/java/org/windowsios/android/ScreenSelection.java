package org.windowsios.android;

final class ScreenSelection {
    static final int AUTO = -1;
    static final int RAMFB = 2;
    private int preferred = AUTO;

    int preference() { return preferred; }

    void prefer(int id) {
        if (id < AUTO || id > RAMFB) throw new IllegalArgumentException("Invalid display source");
        preferred = id;
    }

    int resolve(int[] screens) {
        if (preferred != AUTO) return preferred;
        if (screens.length == 0) return RAMFB;
        int firstGpu = AUTO;
        for (int i = 0; i + 2 < screens.length; i += 3) {
            if (screens[i] == preferred) return preferred;
            if (screens[i] != RAMFB && firstGpu == AUTO) firstGpu = screens[i];
        }
        return firstGpu != AUTO ? firstGpu : screens[0];
    }

    int[] entries(int[] available) {
        boolean second = preferred == 1;
        for (int i = 0; i + 2 < available.length; i += 3) second |= available[i] == 1;
        int[] result = second ? new int[]{RAMFB, 0, 0, 0, 0, 0, 1, 0, 0} :
            new int[]{RAMFB, 0, 0, 0, 0, 0};
        for (int i = 0; i + 2 < result.length; i += 3)
            for (int j = 0; j + 2 < available.length; j += 3)
                if (result[i] == available[j]) {
                    result[i + 1] = available[j + 1];
                    result[i + 2] = available[j + 2];
                    break;
                }
        return result;
    }
}
