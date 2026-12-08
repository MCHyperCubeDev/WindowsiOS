package org.windowsios.android;

final class Touchpad {
    double cursorX = 0.5;
    double cursorY = 0.5;
    private final float slop;
    private final float scrollStep;
    private final long tapTimeout;
    private final long doubleTapTimeout;
    private final float doubleTapSlop;
    private float lastX, lastY, anchorX, anchorY, anchorSpan;
    private double scrollRemainder;
    private int fingers, maximumFingers;
    private long started;
    private long lastTap = -1;
    private float tapX, tapY;
    private boolean moved, cancelled, awaitingDrag, dragged;

    Touchpad(float slop, float scrollStep, long tapTimeout, long doubleTapTimeout, float doubleTapSlop) {
        this.slop = slop;
        this.scrollStep = scrollStep;
        this.tapTimeout = tapTimeout;
        this.doubleTapTimeout = doubleTapTimeout;
        this.doubleTapSlop = doubleTapSlop;
    }

    boolean begin(float positionX, float positionY, long time) {
        fingers = maximumFingers = 1;
        lastX = anchorX = positionX;
        lastY = anchorY = positionY;
        anchorSpan = 0;
        scrollRemainder = 0;
        moved = cancelled = dragged = false;
        started = time;
        awaitingDrag = lastTap >= 0 && time >= lastTap && time - lastTap <= doubleTapTimeout &&
            Math.hypot(positionX - tapX, positionY - tapY) <= doubleTapSlop;
        lastTap = -1;
        return awaitingDrag;
    }

    void changeFingers(int count, float positionX, float positionY, float span) {
        fingers = count;
        maximumFingers = Math.max(maximumFingers, count);
        if (count != 1) awaitingDrag = false;
        lastX = anchorX = positionX;
        lastY = anchorY = positionY;
        anchorSpan = span;
        scrollRemainder = 0;
    }

    int move(float positionX, float positionY, float span, int width, int height) {
        if (cancelled || fingers == 0 || width <= 0 || height <= 0) return 0;
        if (Math.hypot(positionX - anchorX, positionY - anchorY) > slop ||
            Math.abs(span - anchorSpan) > slop) moved = true;
        // Keep the second click at the first click's cursor position until drag intent is clear.
        if (awaitingDrag || (heldButtons() != 0 && !moved)) return 0;
        float deltaX = positionX - lastX;
        float deltaY = positionY - lastY;
        lastX = positionX;
        lastY = positionY;
        if (maximumFingers == 1) {
            cursorX = Math.max(0, Math.min(1, cursorX + deltaX / width));
            cursorY = Math.max(0, Math.min(1, cursorY + deltaY / height));
        } else if (maximumFingers == 2 && fingers == 2 && moved) {
            scrollRemainder += deltaY / scrollStep;
            int wheel = (int)Math.max(-127, Math.min(127, scrollRemainder));
            scrollRemainder -= wheel;
            return wheel;
        }
        return 0;
    }

    int heldButtons() {
        return dragged && fingers == 1 && maximumFingers == 1 ? 1 : 0;
    }

    boolean startDrag() {
        if (!awaitingDrag) return false;
        awaitingDrag = false;
        dragged = true;
        return true;
    }

    boolean startDragOnMove(float x, float y) {
        return awaitingDrag && Math.hypot(x - anchorX, y - anchorY) > slop && startDrag();
    }

    int end(long time) {
        int button = !cancelled && !moved && !dragged && fingers > 0 &&
            time >= started && time - started <= tapTimeout
                ? (maximumFingers == 1 ? 1 : maximumFingers == 2 ? 2 : maximumFingers == 3 ? 4 : 0)
                : 0;
        if (button == 1) {
            lastTap = time;
            tapX = anchorX;
            tapY = anchorY;
        }
        fingers = 0;
        awaitingDrag = false;
        return button;
    }

    void cancel() {
        cancelled = true;
        fingers = 0;
        awaitingDrag = false;
        lastTap = -1;
        scrollRemainder = 0;
    }
}
