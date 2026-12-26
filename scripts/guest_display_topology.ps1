$ErrorActionPreference = 'Stop'

Add-Type @'
using System;
using System.Text;
using System.Runtime.InteropServices;

[Flags]
public enum DisplayDeviceStateFlags : int {
    ATTACHED_TO_DESKTOP = 0x00000001,
    MULTI_DRIVER = 0x00000002,
    PRIMARY_DEVICE = 0x00000004,
    MIRRORING_DRIVER = 0x00000008,
    VGA_COMPATIBLE = 0x00000010,
    REMOVABLE = 0x00000020,
    MODESPRUNED = 0x08000000,
    REMOTE = 0x04000000,
    DISCONNECT = 0x02000000,
    TS_COMPATIBLE = 0x00200000,
    UNMODES = 0x00400000,
    ACTIVE = 0x00000001
}

[StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
public struct DisplayDevice {
    public int cb;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
    public string DeviceName;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
    public string DeviceString;
    public DisplayDeviceStateFlags StateFlags;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
    public string DeviceID;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
    public string DeviceKey;
}

public static class DisplayTopologyProbe {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool EnumDisplayDevices(
        string lpDevice, uint iDevNum, ref DisplayDevice lpDisplayDevice, uint dwFlags);

    [DllImport("user32.dll")]
    private static extern int GetSystemMetrics(int nIndex);

    public static string Run() {
        var output = new StringBuilder();
        output.AppendLine("SM_CMONITORS=" + GetSystemMetrics(80));
        output.AppendLine("SM_XVIRTUALSCREEN=" + GetSystemMetrics(76));
        output.AppendLine("SM_YVIRTUALSCREEN=" + GetSystemMetrics(77));
        output.AppendLine("SM_CXVIRTUALSCREEN=" + GetSystemMetrics(78));
        output.AppendLine("SM_CYVIRTUALSCREEN=" + GetSystemMetrics(79));

        for (uint adapterIndex = 0; ; adapterIndex++) {
            var adapter = new DisplayDevice();
            adapter.cb = Marshal.SizeOf(typeof(DisplayDevice));
            if (!EnumDisplayDevices(null, adapterIndex, ref adapter, 0)) break;
            output.AppendLine("ADAPTER " + adapterIndex);
            output.AppendLine("  name=" + adapter.DeviceName);
            output.AppendLine("  description=" + adapter.DeviceString);
            output.AppendLine("  flags=" + adapter.StateFlags);
            output.AppendLine("  id=" + adapter.DeviceID);

            for (uint monitorIndex = 0; ; monitorIndex++) {
                var monitor = new DisplayDevice();
                monitor.cb = Marshal.SizeOf(typeof(DisplayDevice));
                if (!EnumDisplayDevices(adapter.DeviceName, monitorIndex, ref monitor, 0)) break;
                output.AppendLine("  MONITOR " + monitorIndex);
                output.AppendLine("    name=" + monitor.DeviceName);
                output.AppendLine("    description=" + monitor.DeviceString);
                output.AppendLine("    flags=" + monitor.StateFlags);
                output.AppendLine("    id=" + monitor.DeviceID);
            }
        }
        return output.ToString();
    }
}
'@

[DisplayTopologyProbe]::Run()
