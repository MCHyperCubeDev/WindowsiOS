package org.windowsios.android;

import java.util.Arrays;

public final class FusionWindowLayoutTest {
    public static void main(String[] args) {
        assert Arrays.equals(new int[]{50000, 50000}, FusionWindowLayout.point(200, 200, 400, 400, 640, 320));
        assert FusionWindowLayout.point(100, 20, 400, 400, 640, 320) == null;
        assert FusionWindowLayout.point(Float.NaN, 0, 1, 1, 1, 1) == null;
        assert FusionWindowLayout.point(0, 0, 0, 1, 1, 1) == null;
        assert Arrays.equals(new int[]{0, 0}, FusionWindowLayout.point(0, 100, 400, 400, 640, 320));
        assert FusionWindowLayout.point(400, 200, 400, 400, 640, 320) == null;
        FusionWindowLayout.frame(640, 400, 128 * 1024);
        for (int[] invalid : new int[][]{{641, 2, 10}, {0, 2, 10}, {1, 1, 0}, {1, 1, 131073}})
            try { FusionWindowLayout.frame(invalid[0], invalid[1], invalid[2]); throw new AssertionError(); }
            catch (IllegalArgumentException expected) {}
        System.out.println("PASS overlay letterboxing/input bounds and frame allocation limits");
    }
}
