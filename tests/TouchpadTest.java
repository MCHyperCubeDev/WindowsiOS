package org.windowsios.android;

public final class TouchpadTest {
    private static void testDoubleClickAndDrag() {
        Touchpad pad = new Touchpad(8, 40, 500, 300, 40);
        assert !pad.begin(10, 10, 100);
        assert pad.end(130) == 1;
        assert pad.begin(10, 10, 160) && pad.heldButtons() == 0;
        assert !pad.startDragOnMove(14, 11);
        pad.move(14, 11, 0, 100, 100);
        assert pad.cursorX == 0.5 && pad.cursorY == 0.5 : "Second tap jitter moved the Windows click";
        assert pad.end(190) == 1 && !pad.startDrag() : "Quick second tap should send a normal click";

        assert pad.begin(10, 10, 220);
        assert pad.startDrag() && pad.heldButtons() == 1 : "Holding still should press the left button";
        pad.move(14, 11, 0, 100, 100);
        assert pad.cursorX == 0.5 && pad.heldButtons() == 1;
        pad.move(30, 10, 0, 100, 100);
        assert Math.abs(pad.cursorX - 0.7) < 0.0001 && pad.heldButtons() == 1;
        assert pad.end(900) == 0 && pad.heldButtons() == 0 : "Drag release must not emit an extra click";

        assert !pad.begin(10, 10, 1000);
        assert pad.end(1030) == 1;
        assert pad.begin(10, 10, 1070);
        assert pad.startDragOnMove(25, 10) && pad.heldButtons() == 1;
        pad.move(25, 10, 0, 100, 100);
        pad.cancel();
        assert pad.heldButtons() == 0 && !pad.startDrag();
        assert !pad.begin(10, 10, 1100) && pad.end(1130) == 1;
        assert pad.begin(10, 10, 1160);
        pad.changeFingers(2, 20, 10, 20);
        assert !pad.startDrag() && pad.heldButtons() == 0;
        pad.changeFingers(1, 10, 10, 0);
        assert pad.end(1200) == 2 : "A two-finger tap should still work after a left click";
        assert !pad.begin(10, 10, 1300) && pad.end(1330) == 1;
        assert !pad.begin(80, 10, 1350) && pad.end(1380) == 1;
        assert !pad.begin(80, 10, 1681) : "A late tap must not arm a drag";
    }

    public static void main(String[] arguments) {
        testDoubleClickAndDrag();
        Touchpad pad = new Touchpad(8, 40, 500, 300, 40);
        pad.begin(10, 10, 0);
        assert pad.end(100) == 1;
        pad.cancel();
        pad.begin(10, 10, 100);
        pad.move(30, 20, 0, 100, 100);
        assert Math.abs(pad.cursorX - 0.7) < 0.0001;
        assert Math.abs(pad.cursorY - 0.6) < 0.0001;
        assert pad.end(200) == 0 : "Movement became a left click";
        pad.begin(10, 10, 200);
        pad.changeFingers(2, 20, 10, 20);
        pad.changeFingers(1, 30, 10, 0);
        assert pad.end(300) == 2;
        assert Math.abs(pad.cursorX - 0.7) < 0.0001 : "Adding a finger moved the cursor";
        pad.begin(100, 100, 300);
        pad.changeFingers(2, 100, 100, 40);
        assert pad.move(100, 180, 40, 100, 100) == 2;
        assert pad.move(100, 100, 40, 100, 100) == -2;
        pad.changeFingers(1, 90, 100, 0);
        pad.move(20, 100, 0, 100, 100);
        assert Math.abs(pad.cursorX - 0.7) < 0.0001 : "Lifting a finger jumped the cursor";
        assert pad.end(400) == 0 : "Scrolling became a right click";
        pad.begin(10, 10, 400);
        pad.changeFingers(2, 10, 10, 20);
        pad.move(10, 10, 60, 100, 100);
        assert pad.end(450) == 0 : "Pinch became a right click";
        pad.begin(10, 10, 500);
        pad.changeFingers(3, 10, 10, 20);
        assert pad.end(550) == 4 : "Three-finger tap should be middle click";
        pad.begin(10, 10, 550);
        pad.changeFingers(4, 10, 10, 20);
        assert pad.end(600) == 0 : "Four-finger tap must not click";
        pad.begin(10, 10, 600);
        pad.cancel();
        assert pad.end(650) == 0;
        pad.begin(10, 10, 700);
        assert pad.end(1300) == 0;
        pad.begin(10, 10, 1400);
        pad.move(-500, 500, 0, 100, 100);
        assert pad.cursorX == 0 && pad.cursorY == 1;
        System.out.println("PASS: double click, tap drag, left/right taps, relative pointer, wheel and cancellation");
    }
}
