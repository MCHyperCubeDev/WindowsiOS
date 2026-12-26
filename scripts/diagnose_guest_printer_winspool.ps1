$ErrorActionPreference = 'Stop'
$PrinterName = @(
    'Brother DCP-T426W',
    'Brother DCP-T426W USB IPP'
)

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class WinSpoolNative
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct PRINTER_INFO_2
    {
        public string pServerName;
        public string pPrinterName;
        public string pShareName;
        public string pPortName;
        public string pDriverName;
        public string pComment;
        public string pLocation;
        public IntPtr pDevMode;
        public string pSepFile;
        public string pPrintProcessor;
        public string pDatatype;
        public string pParameters;
        public IntPtr pSecurityDescriptor;
        public uint Attributes;
        public uint Priority;
        public uint DefaultPriority;
        public uint StartTime;
        public uint UntilTime;
        public uint Status;
        public uint cJobs;
        public uint AveragePPM;
    }

    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool OpenPrinter(string printerName, out IntPtr handle, IntPtr defaults);

    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool ClosePrinter(IntPtr handle);

    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode,
        EntryPoint = "GetPrinterW")]
    private static extern bool GetPrinter(
        IntPtr handle, uint level, IntPtr buffer, uint bufferSize,
        out uint bytesNeeded);

    private static Exception LastError(string operation)
    {
        return new Win32Exception(Marshal.GetLastWin32Error(), operation);
    }

    public static PRINTER_INFO_2 Query(string printerName)
    {
        IntPtr handle;
        if (!OpenPrinter(printerName, out handle, IntPtr.Zero))
            throw LastError("OpenPrinter");
        try
        {
            uint needed;
            GetPrinter(handle, 2, IntPtr.Zero, 0, out needed);
            if (needed == 0)
                throw LastError("GetPrinter(size)");
            IntPtr buffer = Marshal.AllocHGlobal((int)needed);
            try
            {
                uint actual;
                if (!GetPrinter(handle, 2, buffer, needed, out actual))
                    throw LastError("GetPrinter");
                return (PRINTER_INFO_2)Marshal.PtrToStructure(
                    buffer, typeof(PRINTER_INFO_2));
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
        $printer = [WinSpoolNative]::Query($name)
        [pscustomobject]@{
            Name = $name
            Present = $true
            Driver = $printer.pDriverName
            Port = $printer.pPortName
            Status = ('0x{0:X8}' -f $printer.Status)
            Attributes = ('0x{0:X8}' -f $printer.Attributes)
            Jobs = $printer.cJobs
            Datatype = $printer.pDatatype
            Processor = $printer.pPrintProcessor
        }
    } catch {
        [pscustomobject]@{
            Name = $name
            Present = $false
            Error = $_.Exception.Message
        }
    }
}

@($result) | ConvertTo-Json -Depth 5
