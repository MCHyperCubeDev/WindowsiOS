package org.windowsios.android;

final class GuestDebugCommand {
    static String shell(String requested, String command) {
        if (!requested.equals("cmd") && !requested.equals("powershell") && !requested.equals("interactive")
                && !requested.equals("launch") && !requested.equals("update"))
            throw new IllegalArgumentException("不支持的执行方式");
        if (requested.equals("update")) return requested;
        if (command == null || command.trim().isEmpty()) throw new IllegalArgumentException("命令不能为空");
        String text = command.trim();
        if (text.equalsIgnoreCase("winver") || text.equalsIgnoreCase("winver.exe")) return "launch";
        return requested;
    }

    static boolean supportsLaunch(String version) {
        return supports(version, 3);
    }

    static boolean supportsClipboard(String version) { return supports(version, 4); }

    private static boolean supports(String version, int requiredMinor) {
        try {
            String[] parts = version.split("\\.");
            int major = Integer.parseInt(parts[0]), minor = Integer.parseInt(parts[1]);
            return major > 1 || major == 1 && minor >= requiredMinor;
        } catch (RuntimeException ignored) { return false; }
    }
}
