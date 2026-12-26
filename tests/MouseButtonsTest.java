package org.windowsios.android;

import static android.view.MotionEvent.*;

public final class MouseButtonsTest {
    public static void main(String[] arguments) {
        int down = MouseButtons.fromMotion(ACTION_BUTTON_PRESS, 0, BUTTON_SECONDARY);
        assert down == 2 : "A right press must set the guest HID right-button bit";
        int chord = MouseButtons.fromMotion(ACTION_BUTTON_PRESS, down, BUTTON_PRIMARY);
        int release = MouseButtons.fromMotion(ACTION_BUTTON_RELEASE, chord, BUTTON_SECONDARY);
        assert release == 1 : "Right release must preserve a held left button";
        assert MouseButtons.fromMotion(ACTION_CANCEL, chord, 0) == 0 : "Cancel must release buttons";
        assert MouseButtons.fromMotion(ACTION_MOVE, BUTTON_BACK, 0) == 0 : "Ignore unmapped HID buttons";
        assert MouseButtons.withBack(release, true) == 3 : "Remapped right must coexist with left";
        assert MouseButtons.withBack(release, false) == 1 : "Releasing remapped right must preserve left";
        assert MouseButtons.withBack(down, false) == 2 : "Releasing the fallback must preserve a real right press";
        System.out.println("PASS: mouse right press/release, held buttons, cancellation and Back remapping");
    }
}
