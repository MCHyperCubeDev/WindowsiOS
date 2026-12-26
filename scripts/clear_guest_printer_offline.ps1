[CmdletBinding()]
param(
    [string[]]$PrinterName = @(
        'Brother DCP-T426W',
        'Brother DCP-T426W USB IPP'
    )
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class WinSpoolOffline
{
    private const uint PRINTER_ATTRIBUTE_WORK_OFFLINE = 0x00000400;

    [StructLayout(LayoutKind.Sequential)]
    private struct PRINTER_DEFAULTS
    {
        public IntPtr pDatatype;
        public IntPtr pDevMode;
        public uint DesiredAccess;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PRINTER_INFO_5
    {
        public IntPtr pPrinterName;
        public IntPtr pPortName;
        public uint Attributes;
        public uint DeviceNotSelectedTimeout;
        public uint TransmissionRetryTimeout;
    }

    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode,
        EntryPoint = "OpenPrinterW")]
    private static extern bool OpenPrinter(
        string printerName, out IntPtr handle, ref PRINTER_DEFAULTS defaults);

    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool ClosePrinter(IntPtr handle);

    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode,
        EntryPoint = "GetPrinterW")]
    private static extern bool GetPrinter(
        IntPtr handle, uint level, IntPtr buffer, uint bufferSize,
        out uint bytesNeeded);

    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode,
        EntryPoint = "SetPrinterW")]
    private static extern bool SetPrinter(
        IntPtr handle, uint level, IntPtr buffer, uint command);

    private static Exception LastError(string operation)
    {
        int error = Marshal.GetLastWin32Error();
        string message = new Win32Exception(error).Message;
        return new Exception(String.Format(
            "{0} failed (Win32 {1}: {2})", operation, error, message));
    }

    public static uint ClearOffline(string printerName)
    {
        PRINTER_DEFAULTS defaults = new PRINTER_DEFAULTS();
        defaults.DesiredAccess = 0x00000004 | 0x00000008; // ADMINISTER | USE
        IntPtr handle;
        if (!OpenPrinter(printerName, out handle, ref defaults))
            throw LastError("OpenPrinter");
        try
        {
            uint needed;
            GetPrinter(handle, 5, IntPtr.Zero, 0, out needed);
            if (needed == 0)
                throw LastError("GetPrinter(size)");
            IntPtr buffer = Marshal.AllocHGlobal((int)needed);
            try
            {
                uint actual;
                if (!GetPrinter(handle, 5, buffer, needed, out actual))
                    throw LastError("GetPrinter");
                PRINTER_INFO_5 printer = (PRINTER_INFO_5)Marshal.PtrToStructure(
                    buffer, typeof(PRINTER_INFO_5));
                uint oldAttributes = printer.Attributes;
                if ((oldAttributes & PRINTER_ATTRIBUTE_WORK_OFFLINE) == 0)
                    return oldAttributes;
                printer.Attributes &= ~PRINTER_ATTRIBUTE_WORK_OFFLINE;
                Marshal.StructureToPtr(printer, buffer, false);
                if (!SetPrinter(handle, 5, buffer, 0))
                    throw new Exception(String.Format(
                        "{0} (attributes 0x{1:X8} -> 0x{2:X8})",
                        LastError("SetPrinter").Message,
                        oldAttributes,
                        printer.Attributes));
                if (!GetPrinter(handle, 5, buffer, needed, out actual))
                    throw LastError("GetPrinter(verify)");
                printer = (PRINTER_INFO_5)Marshal.PtrToStructure(
                    buffer, typeof(PRINTER_INFO_5));
                if ((printer.Attributes & PRINTER_ATTRIBUTE_WORK_OFFLINE) != 0)
                    throw new Exception("The queue still has WORK_OFFLINE after SetPrinter.");
                return printer.Attributes;
            }
            finally
            {
                Marshal.FreeHGlobal(buffer);
            }
        }
        finally
        {
            ClosePrinter(handle);
        }
    }
}
'@

$result = foreach ($name in $PrinterName) {
    try {
        $attributes = [WinSpoolOffline]::ClearOffline($name)
        [pscustomobject]@{
            Name = $name
            Cleared = $true
            Attributes = ('0x{0:X8}' -f $attributes)
        }
    } catch {
        [pscustomobject]@{
            Name = $name
            Cleared = $false
            Error = $_.Exception.Message
        }
    }
}

@($result) | ConvertTo-Json -Depth 4
