package org.windowsios.android;

public final class GuestDebugCommandTest {
    public static void main(String[] args) {
        assert GuestDebugCommand.shell("powershell", " winver ").equals("launch");
        assert GuestDebugCommand.shell("cmd", "WINVER.EXE").equals("launch");
        assert GuestDebugCommand.shell("powershell", "Write-Output 'winver'").equals("powershell");
        assert GuestDebugCommand.shell("interactive", "Start-Process winver").equals("interactive");
        assert GuestDebugCommand.shell("update", "").equals("update");
        assert GuestDebugCommand.shell("launch", "notepad.exe test.txt").equals("launch");
        assert GuestDebugCommand.supportsLaunch("1.3.0") && GuestDebugCommand.supportsLaunch("1.10.0");
        assert !GuestDebugCommand.supportsLaunch("1.2.1") && !GuestDebugCommand.supportsLaunch("");
        try { GuestDebugCommand.shell("cmd", "  "); throw new AssertionError(); }
        catch (IllegalArgumentException expected) {}
        System.out.println("PASS: desktop winver routing, script preservation, agent compatibility and empty commands");
    }
}
