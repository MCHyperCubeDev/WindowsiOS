using System.Diagnostics;
using System.IO.MemoryMappedFiles;
using System.Text;
using System.Text.Json;
using WindowsiOS_Desktop.Services;

string runtime = Path.GetFullPath(args[0]), output = Path.GetFullPath(args[1]);
Directory.CreateDirectory(output);
bool menu = args.Contains("--menu"), inputCheck = args.Contains("--input-check");
int seconds = args.Contains("--seconds") ? int.Parse(args[Array.IndexOf(args, "--seconds") + 1]) : 60;
string iso = args.Contains("--iso") ? args[Array.IndexOf(args, "--iso") + 1] : "";
string disk = args.Contains("--disk") ? args[Array.IndexOf(args, "--disk") + 1] : "";
bool existingOverlay = args.Contains("--existing-overlay");
bool temporaryOverlay = args.Contains("--temporary-overlay") || existingOverlay;
string sourceDisk = disk;
DateTime? sourceModified = disk.Length == 0 ? null : File.GetLastWriteTimeUtc(disk);
if (temporaryOverlay)
{
    if (disk.Length == 0) throw new Exception("--temporary-overlay requires --disk.");
    string imageTool = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "qemu", "qemu-img.exe");
    string overlay = existingOverlay ? Path.GetFullPath(args[Array.IndexOf(args, "--existing-overlay") + 1]) :
        Path.Combine(output, "boot-overlay.qcow2");
    if (existingOverlay)
    {
        if (DiskImage.Format(overlay) != "qcow2" || string.Equals(Path.GetFullPath(sourceDisk),
            overlay, StringComparison.OrdinalIgnoreCase)) throw new Exception("Invalid temporary overlay.");
    }
    else
    {
        if (File.Exists(overlay)) throw new Exception("Choose a new output directory; the boot overlay already exists.");
        var create = new ProcessStartInfo(imageTool) { UseShellExecute = false, CreateNoWindow = true };
        foreach (string value in new[] { "create", "-f", "qcow2", "-F", DiskImage.Format(disk),
            "-b", Path.GetFullPath(disk), overlay }) create.ArgumentList.Add(value);
        using var tool = Process.Start(create) ?? throw new Exception("Cannot create temporary overlay.");
        tool.WaitForExit();
        if (tool.ExitCode != 0) throw new Exception("Temporary overlay creation failed.");
    }
    disk = overlay;
}
var config = new VmConfiguration { IsoPath = iso, DiskPath = disk, DiskReadOnly = !temporaryOverlay,
    FirmwareMenu = menu, MemoryMiB = 4096,
    JitMiB = args.Contains("--jit") ? int.Parse(args[Array.IndexOf(args, "--jit") + 1]) : 256 };
byte[]? DiskHash()
{
    if (disk.Length == 0 || temporaryOverlay) return null;
    using var file = File.OpenRead(disk);
    return System.Security.Cryptography.SHA256.HashData(file);
}
byte[]? originalDiskHash = DiskHash();
if (config.Validate() is { } validation) throw new Exception(validation);
if (QemuKeyboard.Qcode(0x28) != "ret" || QemuKeyboard.Qcode(0xe5) != "shift_r" ||
    QemuKeyboard.Qcode(0x58) != "kp_enter" || QemuKeyboard.Qcode(0xff) != null)
    throw new Exception("Physical keyboard mapping failed.");
string mappingName = "Local\\WindowsiOS-QemuTest-" + Guid.NewGuid().ToString("N");
using var mapping = MemoryMappedFile.CreateNew(mappingName,
    VmSession.FrameOffset + 4096 * 4096 * 4);
File.WriteAllText(Path.Combine(output, "mapping.txt"), mappingName);
using var view = mapping.CreateViewAccessor();
using var mutex = new Mutex();
view.Write(0, 0x4d564957u); view.Write(4, 1u);
var clock = Stopwatch.StartNew();
var backend = QemuRuntime.Start(config, view, mutex, runtime, Path.Combine(output, "state"));
Task<string> stderr = backend.Process.StandardError.ReadToEndAsync();
if (args.Contains("--crash-owner"))
{
    await backend.CommandAsync("query-status");
    File.WriteAllText(Path.Combine(output, "qemu.pid"), backend.Process.Id.ToString());
    Console.WriteLine("Ready for external owner termination.");
    await Task.Delay(Timeout.Infinite);
}
var history = new List<object>();
byte[]? pixels = null;
int width = 0, height = 0;
ulong frames = 0;
var snapshots = new Dictionary<string, byte[]>();
int action = 0;
bool controlChecked = false;
double nextBootKey = 0.5, nextReport = 0;
void Key(uint usage, bool down)
{
    mutex.WaitOne();
    try
    {
        uint head = view.ReadUInt32(68);
        long offset = 128 + head % 256 * 20;
        view.Write(offset, 1u); view.Write(offset + 4, usage); view.Write(offset + 8, down ? 1u : 0u);
        view.Write(68, head + 1);
    }
    finally { mutex.ReleaseMutex(); }
}
void Save(string label)
{
    if (pixels == null) throw new Exception("No frame for " + label);
    snapshots[label] = (byte[])pixels.Clone();
    using var file = File.Create(Path.Combine(output, label + ".ppm"));
    file.Write(Encoding.ASCII.GetBytes($"P6\n{width} {height}\n255\n"));
    byte[] rgb = new byte[width * height * 3];
    for (int i = 0; i < width * height; i++)
    {
        rgb[i * 3] = pixels[i * 4 + 2]; rgb[i * 3 + 1] = pixels[i * 4 + 1]; rgb[i * 3 + 2] = pixels[i * 4];
    }
    file.Write(rgb);
}
try
{
    while (clock.Elapsed.TotalSeconds < seconds && !backend.Process.HasExited &&
        !File.Exists(Path.Combine(output, "stop")))
    {
        mutex.WaitOne();
        try
        {
            frames = view.ReadUInt64(32);
            width = (int)view.ReadUInt32(48); height = (int)view.ReadUInt32(52);
            if (width > 0 && height > 0)
            {
                int bytes = checked(width * height * 4);
                pixels = new byte[bytes]; view.ReadArray(VmSession.FrameOffset, pixels, 0, bytes);
            }
            int length = (int)view.ReadUInt32(64);
            byte[] log = new byte[length]; view.ReadArray(5248, log, 0, length);
            File.WriteAllBytes(Path.Combine(output, "native.log"), log);
        }
        finally { mutex.ReleaseMutex(); }
        double now = clock.Elapsed.TotalSeconds;
        if (!controlChecked && now >= 20)
        {
            bool rejected = false;
            try { await backend.CommandAsync("windowsios-invalid-command"); }
            catch (IOException) { rejected = true; }
            if (!rejected) throw new Exception("QMP command error was not propagated.");
            await backend.CommandAsync("stop");
            var paused = await backend.CommandAsync("query-status");
            if (paused.GetProperty("running").GetBoolean()) throw new Exception("QMP pause did not stop vCPUs.");
            await backend.CommandAsync("cont");
            var running = await backend.CommandAsync("query-status");
            if (!running.GetProperty("running").GetBoolean()) throw new Exception("QMP resume failed.");
            var cpus = await backend.CommandAsync("query-cpus-fast");
            if (cpus.GetArrayLength() != config.CpuCount) throw new Exception("vCPU configuration mismatch.");
            var jit = await backend.CommandAsync("human-monitor-command",
                new Dictionary<string, object> { ["command-line"] = "info jit" });
            File.WriteAllText(Path.Combine(output, "jit.txt"), jit.GetString());
            var pci = await backend.CommandAsync("query-pci");
            File.WriteAllText(Path.Combine(output, "pci.json"), pci.GetRawText());
            bool hdaFound = pci.EnumerateArray().SelectMany(bus => bus.GetProperty("devices").EnumerateArray())
                .Any(device => device.GetProperty("id").GetProperty("vendor").GetInt32() == 0x8086 &&
                    device.GetProperty("id").GetProperty("device").GetInt32() == 0x2668);
            if (!hdaFound)
                throw new Exception("Intel ICH6 HDA device missing from QEMU PCI bus.");
            if (iso.Length != 0)
            {
                var blocks = await backend.CommandAsync("query-block");
                File.WriteAllText(Path.Combine(output, "block-devices.json"), blocks.GetRawText());
                var optical = blocks.EnumerateArray().Single(device =>
                    device.TryGetProperty("inserted", out var image) &&
                    image.GetProperty("node-name").GetString() == "cdrom");
                if (!optical.GetProperty("removable").GetBoolean() ||
                    !optical.GetProperty("inserted").GetProperty("ro").GetBoolean() ||
                    !optical.GetProperty("qdev").GetString()!.Contains("installer-cd", StringComparison.Ordinal))
                    throw new Exception("Installer ISO is not a read-only removable optical drive.");
                Console.WriteLine("PASS: installer ISO is attached through the USB SCSI CD-ROM device.");
            }
            if (disk.Length != 0)
            {
                var nodes = await backend.CommandAsync("query-named-block-nodes");
                File.WriteAllText(Path.Combine(output, "block-nodes.json"), nodes.GetRawText());
                var system = nodes.EnumerateArray().Single(node => node.GetProperty("node-name").GetString() == "system");
                if (system.GetProperty("drv").GetString() != DiskImage.Format(disk) ||
                    system.GetProperty("ro").GetBoolean() != config.DiskReadOnly ||
                    system.GetProperty("image").GetProperty("virtual-size").GetInt64() < 512)
                    throw new Exception("System disk format/read-only attachment mismatch.");
                if (temporaryOverlay && !nodes.EnumerateArray().Any(node =>
                    node.GetProperty("drv").GetString() == "raw" &&
                    node.GetProperty("ro").GetBoolean() &&
                    node.TryGetProperty("image", out var image) &&
                    Path.GetFullPath(image.GetProperty("filename").GetString()!) == Path.GetFullPath(sourceDisk)))
                    throw new Exception("Original disk is not a read-only backing image.");
                Console.WriteLine("PASS: QEMU reports disk format/capacity and the original disk is read-only.");
            }
            Console.WriteLine("PASS: QMP correlates errors, pauses/resumes vCPUs and reports configured CPU topology.");
            controlChecked = true;
        }
        if (inputCheck)
        {
            (double Time, string? Label, uint Key, bool Down)[] schedule =
            [
                (32, null, 0x51, true), (32.15, null, 0x51, false), (34, "down", 0, false),
                (35, null, 0x28, true), (35.15, null, 0x28, false), (39, "enter", 0, false),
                (41, null, 0x29, true), (41.15, null, 0x29, false), (45, "escape", 0, false),
            ];
            if (action < schedule.Length && now >= schedule[action].Time)
            {
                var step = schedule[action++];
                if (step.Label != null) Save(step.Label); else Key(step.Key, step.Down);
            }
        }
        if (!menu && iso.Length > 0 && now >= nextBootKey && now < 50)
        {
            Key(0x2c, true); await Task.Delay(150); Key(0x2c, false); nextBootKey += 1;
        }
        if (now >= nextReport)
        {
            var item = new { seconds = Math.Round(now, 2), frames, width, height };
            history.Add(item); Console.WriteLine(JsonSerializer.Serialize(item));
            if (pixels != null) Save("frame-" + (int)now);
            nextReport += 10;
        }
        await Task.Delay(100);
    }
    if (pixels == null || frames == 0) throw new Exception("No QEMU framebuffer.");
    Save("framebuffer");
    if (inputCheck)
    {
        if (!snapshots.ContainsKey("escape") || snapshots["down"].SequenceEqual(snapshots["enter"]) ||
            !snapshots["down"].SequenceEqual(snapshots["escape"]))
            throw new Exception("Physical input did not open submenu and return to parent.");
        Console.WriteLine("PASS: QMP USB Down/Enter/Escape opens submenu and restores parent pixels.");
    }
}
finally
{
    await backend.DisposeAsync();
    string errors = await stderr;
    File.WriteAllText(Path.Combine(output, "stderr.log"), errors);
    File.WriteAllText(Path.Combine(output, "result.json"), JsonSerializer.Serialize(new
    {
        command = backend.Process.StartInfo.ArgumentList, history, backend.Process.ExitCode,
        config, writableSystemDisk = disk.Length != 0 && !config.DiskReadOnly,
        temporaryOverlay, sourceDisk, elapsedSeconds = clock.Elapsed.TotalSeconds,
    }, new JsonSerializerOptions { WriteIndented = true }));
    backend.Process.Dispose();
}
if (originalDiskHash != null &&
    !originalDiskHash.SequenceEqual(DiskHash()!))
    throw new Exception("Read-only disk was modified.");
if (temporaryOverlay && File.GetLastWriteTimeUtc(sourceDisk) != sourceModified)
    throw new Exception("Original backing disk modification time changed.");
Console.WriteLine("PASS: full QEMU runtime, display, logging and cooperative quit; imported disk bytes preserved.");

namespace WindowsiOS_Desktop.Services
{
    internal static class VmSession { internal const int FrameOffset = 267392; }
}
