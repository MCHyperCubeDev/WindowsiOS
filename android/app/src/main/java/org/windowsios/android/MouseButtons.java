package org.windowsios.android;

import android.view.MotionEvent;

final class MouseButtons {
    private static final int MASK = MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY | MotionEvent.BUTTON_TERTIARY;

    static int fromMotion(int action, int buttons, int changed) {
        if (action == MotionEvent.ACTION_CANCEL) return 0;
        if (action == MotionEvent.ACTION_BUTTON_PRESS) buttons |= changed;
        if (action == MotionEvent.ACTION_BUTTON_RELEASE) buttons &= ~changed;
        return buttons & MASK;
    }

    static int withBack(int buttons, boolean mouseBackDown) {
        return mouseBackDown ? buttons | MotionEvent.BUTTON_SECONDARY : buttons;
    }
}
