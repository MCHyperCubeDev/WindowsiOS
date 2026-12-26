package org.windowsios.android;

public final class ClipboardStateTest {
    private static void check(boolean value) { if (!value) throw new AssertionError(); }
    public static void main(String[] args) {
        ClipboardState state = new ClipboardState();
        state.host("中文 😀\r\nC:\\text\t\"quoted\"");
        ClipboardState.Snapshot first = state.snapshot(100);
        check(first.text.equals("中文 😀\nC:\\text\t\"quoted\"") && !first.enabled);
        check(state.exchange(first.epoch, first.revision, "inactive", 100).text == null);
        state.active(true, 100);
        ClipboardState.Snapshot guest = state.exchange(first.epoch, first.revision, "Windows 😀", 100);
        check(guest.accepted && guest.fromGuest && guest.revision == first.revision + 1);
        ClipboardState.Snapshot echo = state.exchange(guest.epoch, guest.revision, "Windows 😀", 101);
        check(echo.accepted && echo.revision == guest.revision);
        state.host("new phone copy");
        ClipboardState.Snapshot stale = state.exchange(guest.epoch, guest.revision, "old Windows copy", 101);
        check(!stale.accepted && stale.text.equals("new phone copy"));
        check(!state.exchange("old-epoch", stale.revision, "old connection", 101).accepted);
        check(!state.exchange(stale.epoch, stale.revision, "expired foreground", 3200).enabled);
        state.active(true, 4000);
        ClipboardState.Snapshot empty = state.exchange(stale.epoch, stale.revision, "", 4000);
        check(empty.accepted && empty.text.isEmpty());
        state.active(false, 4001);
        check(!state.exchange(empty.epoch, empty.revision, "disabled", 4001).accepted);
        state.active(true, 4002);
        check(state.snapshot(4002).text.isEmpty());
        try { ClipboardState.normalize("bad\0text"); throw new AssertionError(); } catch (IllegalArgumentException expected) {}
        try { ClipboardState.normalize(new String(new char[65537]).replace('\0', 'A')); throw new AssertionError(); }
        catch (IllegalArgumentException expected) {}
        check(GuestDebugCommand.supportsClipboard("1.4.0") && GuestDebugCommand.supportsClipboard("2.0"));
        check(!GuestDebugCommand.supportsClipboard("1.3.1"));
        System.out.println("PASS: bidirectional clipboard versions, Unicode/newlines, echo suppression, stale uploads, foreground lease, empty values and limits");
    }
}
