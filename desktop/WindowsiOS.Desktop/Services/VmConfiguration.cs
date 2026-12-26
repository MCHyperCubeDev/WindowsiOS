using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.Win32.SafeHandles;

namespace WindowsiOS_Desktop.Services;

internal sealed record VmConfiguration
{
    internal static string DirectoryPath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WindowsiOS", "Desktop");
    internal static string SettingsPath => Path.Combine(DirectoryPath, "vm.json");
    public string IsoPath { get; init; } = string.Empty;
    public string QemuPath { get; init; } = string.Empty;
    public string DiskPath { get; init; } = string.Empty;
    public bool DiskReadOnly { get; init; } = true;
    public int MemoryMiB { get; init; } = 2048;
    public int JitMiB { get; init; } = 256;
    public int CpuCount { get; init; } = 4;
    public bool FirmwareMenu { get; init; }
    public bool AudioEnabled { get; init; } = true;
    public bool NetworkEnabled { get; init; } = true;
    public string PortForwards { get; init; } = string.Empty;

    internal static VmConfiguration Load(string path)
    {
        if (!File.Exists(path)) return new();
        return JsonSerializer.Deserialize<VmConfiguration>(File.ReadAllText(path))
            ?? throw new InvalidDataException("Configuration is empty.");
    }

    internal void Save(string path)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
        string temporary = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            File.WriteAllText(temporary, JsonSerializer.Serialize(this, new JsonSerializerOptions { WriteIndented = true }));
            File.Move(temporary, path, true);
        }
        finally { if (File.Exists(temporary)) File.Delete(temporary); }
    }

    // Keys are localized by the view; validation can also run without WinUI.
    internal string? Validate()
    {
        if (MemoryMiB is < 512 or > 65536 || MemoryMiB % 64 != 0) return "InvalidMemory";
        if (JitMiB is < 32 or > 2048 || JitMiB % 16 != 0) return "InvalidJit";
        if (CpuCount is < 1 or > 32) return "InvalidCpu";
        if (QemuPath.Length != 0 && !File.Exists(QemuPath)) return "QemuNotFound";
        try { PortForward.Parse(PortForwards); }
        catch (FormatException) { return "InvalidPortForwards"; }
        if (IsoPath.Length != 0 && !File.Exists(IsoPath)) return "IsoNotFound";
        if (DiskPath.Length == 0) return null;
        if (!File.Exists(DiskPath)) return "DiskNotFound";
        if (IsoPath.Length != 0 && string.Equals(Path.GetFullPath(DiskPath),
            Path.GetFullPath(IsoPath), StringComparison.OrdinalIgnoreCase)) return "DiskIsIso";
        try { DiskImage.Format(DiskPath); }
        catch (InvalidDataException) { return "InvalidDisk"; }
        return null;
    }

    internal static void CreateDisk(string path, int sizeGiB)
    {
        if (sizeGiB is < 1 or > 2048) throw new ArgumentOutOfRangeException(nameof(sizeGiB));
        using var image = new FileStream(path, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None);
        SizeEmptyDisk(image, sizeGiB);
    }

    internal static void CreateDiskPlaceholder(string path, int sizeGiB)
    {
        if (sizeGiB is < 1 or > 2048) throw new ArgumentOutOfRangeException(nameof(sizeGiB));
        using var image = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.None);
        SizeEmptyDisk(image, sizeGiB);
    }

    private static void SizeEmptyDisk(FileStream image, int sizeGiB)
    {
        // FileSavePicker can return an existing image; never truncate its contents.
        if (image.Length != 0) throw new IOException("The selected file is not empty. Choose a new image path.");
        if (!DeviceIoControl(image.SafeFileHandle, 0x000900c4, 0, 0, 0, 0, out _, 0))
            throw new Win32Exception(Marshal.GetLastWin32Error());
        image.SetLength(checked((long)sizeGiB << 30));
        image.Flush(true);
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DeviceIoControl(SafeFileHandle file, uint code, nint input, uint inputSize,
        nint output, uint outputSize, out uint returned, nint overlapped);
}
