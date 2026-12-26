namespace WindowsiOS_Desktop.Services;

internal static class QemuInstallation
{
    internal const string ExecutableName = "qemu-system-aarch64.exe";

    internal static string Resolve(string configuredPath, string runtimeDirectory)
    {
        if (configuredPath.Length != 0)
        {
            string path = Path.GetFullPath(configuredPath);
            if (!File.Exists(path)) throw new FileNotFoundException("Configured QEMU executable is missing.", path);
            return path;
        }
        string installed = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles),
            "qemu", ExecutableName);
        string bundled = Path.Combine(runtimeDirectory, "qemu", ExecutableName);
        if (File.Exists(installed)) return installed;
        if (File.Exists(bundled)) return bundled;
        throw new FileNotFoundException("Install QEMU or select its ARM64 system executable.", installed);
    }
}
