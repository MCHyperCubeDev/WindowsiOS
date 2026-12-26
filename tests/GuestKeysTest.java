package org.windowsios.android;

public final class GuestKeysTest {
    public static void main(String[] arguments) {
        StringBuilder events = new StringBuilder();
        GuestKeys keys = new GuestKeys((key, down) -> events.append(key).append(down ? "+ " : "- "));
        keys.set(0xe0, GuestKeys.SCREEN, true);
        keys.set(0xe0, GuestKeys.HARDWARE, true);
        keys.set(0xe0, GuestKeys.HARDWARE, false);
        keys.set(6, GuestKeys.SCREEN, true);
        keys.set(6, GuestKeys.SCREEN, false);
        assert keys.held(0xe0, GuestKeys.SCREEN);
        keys.set(0xe0, GuestKeys.SHORTCUT, true);
        keys.release(GuestKeys.SHORTCUT);
        assert events.toString().equals("224+ 6+ 6- ") : events;
        keys.release(GuestKeys.SCREEN | GuestKeys.HARDWARE);
        keys.release(GuestKeys.SCREEN);
        assert events.toString().equals("224+ 6+ 6- 224- ") : events;
        System.out.println("PASS: persistent modifiers, shared sources and idempotent release");
    }
}
