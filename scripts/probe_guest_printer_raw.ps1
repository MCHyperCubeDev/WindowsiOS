# Queues one NUL byte to check the print transport, not the printer's page language.
[CmdletBinding()]
param(
    [ValidateNotNullOrEmpty()]
    [string]$PrinterName = 'Brother DCP-T426W'
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class WinSpoolRawProbe
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DOC_INFO_1
    {
        public string pDocName;
        public string pOutputFile;
        public string pDatatype;
    }

    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode,
        EntryPoint = "OpenPrinterW")]
    private static extern bool OpenPrinter(string name, out IntPtr handle, IntPtr defaults);
    [DllImport("winspool.drv", SetLastError = true, CharSet = CharSet.Unicode,
        EntryPoint = "StartDocPrinterW")]
    private static extern uint StartDocPrinter(IntPtr handle, uint level, ref DOC_INFO_1 doc);
    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool StartPagePrinter(IntPtr handle);
    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool WritePrinter(IntPtr handle, byte[] bytes, uint count, out uint written);
    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool EndPagePrinter(IntPtr handle);
    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool EndDocPrinter(IntPtr handle);
    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool AbortPrinter(IntPtr handle);
    [DllImport("winspool.drv", SetLastError = true)]
    private static extern bool ClosePrinter(IntPtr handle);

    private static Exception LastError(string operation)
    {
        int error = Marshal.GetLastWin32Error();
        return new Exception(String.Format("{0} failed (Win32 {1}: {2})",
            operation, error, new Win32Exception(error).Message));
    }

    public static uint Send(string name)
    {
        IntPtr handle;
        if (!OpenPrinter(name, out handle, IntPtr.Zero)) throw LastError("OpenPrinter");
        bool active = false;
        try
        {
            DOC_INFO_1 doc = new DOC_INFO_1();
            doc.pDocName = "WindowsiOS USB transport probe (1 NUL byte)";
            doc.pDatatype = "RAW";
            uint job = StartDocPrinter(handle, 1, ref doc);
            if (job == 0) throw LastError("StartDocPrinter");
            active = true;
            if (!StartPagePrinter(handle)) throw LastError("StartPagePrinter");
            uint written;
            if (!WritePrinter(handle, new byte[] { 0 }, 1, out written))
                throw LastError("WritePrinter");
            if (written != 1) throw new Exception("WritePrinter did not accept the probe byte.");
            if (!EndPagePrinter(handle)) throw LastError("EndPagePrinter");
            if (!EndDocPrinter(handle)) throw LastError("EndDocPrinter");
            active = false;
            return job;
        }
        finally
        {
            if (active) AbortPrinter(handle);
            ClosePrinter(handle);
        }
    }
}
'@

$job = [WinSpoolRawProbe]::Send($PrinterName)
[pscustomobject]@{
    Printer = $PrinterName
    JobId = $job
    AcceptedBytes = 1
    Meaning = 'Accepted by the Windows spooler. Check Android OUT bytes separately; this is not a printable test page.'
} | ConvertTo-Json
