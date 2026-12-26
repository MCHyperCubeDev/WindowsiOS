using WindowsiOS_Desktop.Services;
using System.Buffers.Binary;

string directory = Path.Combine(Path.GetFullPath(args[0]), "configuration-" + Guid.NewGuid().ToString("N"));
Directory.CreateDirectory(directory);
int checks = 0;
void Check(bool condition, string name)
{
    checks++;
    if (!condition) throw new Exception(name);
    Console.WriteLine("PASS: " + name);
}
var config = new VmConfiguration();
var uart = new UartLog();
Check(uart.Decode("\x1b[3") == "" && uart.Decode("1mUEFI\x1b[0m  boot") == "UEFI boot",
    "split UART color sequences do not pollute logs");
Check(uart.Decode("\x1b[01;01HReady\r\n") == "\nReady\r\n",
    "UART cursor positioning becomes readable log lines");
Check(config.Validate() == null, "default firmware-only configuration");
Check((config with { MemoryMiB = 0 }).Validate() == "InvalidMemory", "reject zero memory");
Check((config with { MemoryMiB = 513 }).Validate() == "InvalidMemory", "reject misaligned memory");
Check((config with { JitMiB = 31 }).Validate() == "InvalidJit", "reject too-small cache");
Check((config with { JitMiB = 257 }).Validate() == "InvalidJit", "reject misaligned cache");
Check((config with { CpuCount = 0 }).Validate() == "InvalidCpu", "reject zero vCPUs");
Check((config with { CpuCount = 33 }).Validate() == "InvalidCpu", "reject unsupported CPU topology");
Check((config with { QemuPath = Path.Combine(directory, "missing.exe") }).Validate() == "QemuNotFound", "missing configured runtime");
var forwards = PortForward.Parse("tcp:33890:3389\nudp:5353:53:lan");
Check(forwards[0].QemuArgument == "hostfwd=tcp:127.0.0.1:33890-:3389" &&
    forwards[1].QemuArgument == "hostfwd=udp:0.0.0.0:5353-:53", "NAT mapping preserves protocol and explicit LAN access");
Check((config with { PortForwards = "tcp:22:22\ntcp:22:80" }).Validate() == "InvalidPortForwards",
    "duplicate host ports are rejected");
Check((config with { PortForwards = "tcp:1:65536" }).Validate() == "InvalidPortForwards",
    "out-of-range forwarding port is rejected");
Check((config with { PortForwards = "tcp:22:22,hostfwd=tcp::1-:2" }).Validate() == "InvalidPortForwards",
    "forward rules cannot inject QEMU options");
Check((config with { IsoPath = Path.Combine(directory, "missing.iso") }).Validate() == "IsoNotFound", "missing ISO");
Check((config with { DiskPath = Path.Combine(directory, "missing.img") }).Validate() == "DiskNotFound", "missing disk");
string raw = Path.Combine(directory, "中文 硬盘.img");
VmConfiguration.CreateDisk(raw, 5);
Check(new FileInfo(raw).Length == 5L << 30, "new sparse disk exceeds 4 GiB");
config = config with { DiskPath = raw, MemoryMiB = 1024, JitMiB = 64, CpuCount = 2, FirmwareMenu = true,
    AudioEnabled = false, NetworkEnabled = false, PortForwards = "tcp:33890:3389" };
Check(config.Validate() == null, "Unicode raw disk is valid");
string settings = Path.Combine(directory, "vm.json");
config.Save(settings);
Check(VmConfiguration.Load(settings) == config, "configuration round trip preserves every setting");
Check((config with { IsoPath = raw }).Validate() == "DiskIsIso", "reject same ISO and disk file");
using (var file = File.OpenWrite(raw)) { file.Write("preserve"u8); }
bool rejected = false;
try { VmConfiguration.CreateDiskPlaceholder(raw, 1); }
catch (IOException) { rejected = true; }
using (var file = File.OpenRead(raw))
{
    byte[] head = new byte[8]; file.ReadExactly(head);
    Check(rejected && head.AsSpan().SequenceEqual("preserve"u8) && file.Length == 5L << 30,
        "existing image is never truncated by disk creation");
}
rejected = false;
try { VmConfiguration.CreateDisk(raw, 1); } catch (IOException) { rejected = true; }
Check(rejected, "create-new refuses existing paths");
string qcow = Path.Combine(directory, "wrong.img");
var bytes = new byte[512]; bytes[0] = (byte)'Q'; bytes[1] = (byte)'F'; bytes[2] = (byte)'I'; bytes[3] = 0xfb;
File.WriteAllBytes(qcow, bytes);
Check((config with { DiskPath = qcow }).Validate() == "InvalidDisk", "reject malformed QCOW2 despite .img extension");
BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(4), 3);
BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(20), 16);
BinaryPrimitives.WriteUInt64BigEndian(bytes.AsSpan(24), 5UL << 30);
File.WriteAllBytes(qcow, bytes);
Check((config with { DiskPath = qcow }).Validate() == null && DiskImage.Format(qcow) == "qcow2",
    "QCOW2 v3 header selects qcow2 even with .img extension");
BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(4), 2);
File.WriteAllBytes(qcow, bytes);
Check((config with { DiskPath = qcow }).Validate() == null, "QCOW2 v2 is accepted");
BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(32), 2); File.WriteAllBytes(qcow, bytes);
Check((config with { DiskPath = qcow }).Validate() == "InvalidDisk", "encrypted QCOW2 needs an explicit key workflow");
"vhdxfile"u8.CopyTo(bytes); File.WriteAllBytes(qcow, bytes);
Check((config with { DiskPath = qcow }).Validate() == "InvalidDisk", "reject VHDX despite .img extension");
Check(HidKeyboard.Usage(0x41, 0, false) == 4 && HidKeyboard.Usage(0x5a, 0, false) == 29, "alphabet HID mapping");
Check(HidKeyboard.Usage(0x11, 0, true) == 0xe4 && HidKeyboard.Usage(0x10, 0x36, false) == 0xe5,
    "right modifiers retain their identity");
Check(HidKeyboard.Usage(0x0d, 0, true) == 0x58 && HidKeyboard.Usage(0x0d, 0, false) == 0x28,
    "keypad Enter is distinct");
Console.WriteLine($"{checks} configuration/input checks, 0 failures. Artifacts: {directory}");
