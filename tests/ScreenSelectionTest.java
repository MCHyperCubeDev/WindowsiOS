package org.windowsios.android;

public final class ScreenSelectionTest {
    public static void main(String[] arguments) {
        ScreenSelection selection = new ScreenSelection();
        int[] ramfb = {ScreenSelection.RAMFB, 800, 600};
        int[] both = {ScreenSelection.RAMFB, 800, 600, 0, 1366, 768};
        int[] three = {ScreenSelection.RAMFB, 800, 600, 0, 1366, 768, 1, 1024, 768};
        assert selection.resolve(new int[0]) == ScreenSelection.RAMFB;
        assert selection.resolve(ramfb) == ScreenSelection.RAMFB;
        assert selection.resolve(both) == 0; // Automatic firmware-to-GPU handoff.
        selection.prefer(ScreenSelection.RAMFB);
        assert selection.resolve(both) == ScreenSelection.RAMFB;
        assert selection.resolve(three) == ScreenSelection.RAMFB;
        selection.prefer(1);
        assert selection.resolve(three) == 1;
        assert selection.resolve(ramfb) == 1; // A manual source stays selected while unavailable.
        assert selection.resolve(new int[0]) == 1;
        assert java.util.Arrays.equals(selection.entries(ramfb),
            new int[]{ScreenSelection.RAMFB, 800, 600, 0, 0, 0, 1, 0, 0});
        assert selection.resolve(three) == 1; // Keep the request across a disconnected output.
        ScreenSelection restored = new ScreenSelection();
        restored.prefer(selection.preference());
        assert restored.resolve(three) == 1;
        selection.prefer(ScreenSelection.AUTO);
        assert selection.resolve(both) == 0;
        assert java.util.Arrays.equals(selection.entries(both),
            new int[]{ScreenSelection.RAMFB, 800, 600, 0, 1366, 768});
        for (int id : new int[]{-2, 3, Integer.MAX_VALUE}) {
            try {
                selection.prefer(id);
                throw new AssertionError("Accepted invalid display source");
            } catch (IllegalArgumentException expected) {}
        }
        System.out.println("ScreenSelection: PASS");
    }
}
