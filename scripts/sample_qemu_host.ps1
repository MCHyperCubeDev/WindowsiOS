param(
    [Parameter(Mandatory)][int]$QemuProcessId,
    [Parameter(Mandatory)][string]$Output,
    [int]$Rounds = 80,
    [long]$FocusStart = 0,
    [long]$FocusEnd = 0,
    [int]$ReturnStackOffset = -1
)
$ErrorActionPreference = 'Stop'
if (![Environment]::Is64BitProcess) { throw 'Run this sampler in 64-bit PowerShell.' }
if ($Rounds -lt 1 -or $Rounds -gt 1000) { throw 'Choose 1 to 1000 sampling rounds.' }
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class QemuHostSample {
    [StructLayout(LayoutKind.Sequential)]
    public struct Region {
        public IntPtr BaseAddress, AllocationBase;
        public uint AllocationProtect;
        public ushort PartitionId;
        public UIntPtr RegionSize;
        public uint State, Protect, Type;
    }
    [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint access, bool inherit, int id);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenThread(uint access, bool inherit, int id);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern uint SuspendThread(IntPtr thread);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern uint ResumeThread(IntPtr thread);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool GetThreadContext(IntPtr thread, IntPtr context);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool ReadProcessMemory(
        IntPtr process, IntPtr address, out long value, UIntPtr size, out UIntPtr read);
    [DllImport("kernel32.dll")] public static extern UIntPtr VirtualQueryEx(IntPtr process, IntPtr address, out Region region, UIntPtr size);
    [DllImport("kernel32.dll")] public static extern int GetThreadDescription(IntPtr thread, out IntPtr description);
    [DllImport("kernel32.dll")] public static extern IntPtr LocalFree(IntPtr memory);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);
    public static long InstructionPointer(IntPtr thread, IntPtr process, long focusStart,
        long focusEnd, int returnOffset, out long caller) {
        caller = 0;
        IntPtr allocation = Marshal.AllocHGlobal(1248);
        IntPtr context = new IntPtr((allocation.ToInt64() + 15) & ~15L);
        bool suspended = false;
        try {
            Marshal.WriteInt32(context, 48, 0x00100001); // AMD64 CONTEXT_CONTROL
            if (SuspendThread(thread) == uint.MaxValue) return 0;
            suspended = true;
            if (!GetThreadContext(thread, context)) return 0;
            long rip = Marshal.ReadInt64(context, 248);
            if (returnOffset >= 0 && rip >= focusStart && rip < focusEnd) {
                long stack = Marshal.ReadInt64(context, 152);
                UIntPtr read;
                if (!ReadProcessMemory(process, new IntPtr(stack + returnOffset),
                    out caller, new UIntPtr(8), out read) || read.ToUInt64() != 8) caller = 0;
            }
            return rip;
        } finally {
            if (suspended) ResumeThread(thread);
            Marshal.FreeHGlobal(allocation);
        }
    }
}
'@

$process = Get-Process -Id $QemuProcessId
if ($process.ProcessName -notlike 'qemu*') { throw 'The selected process is not QEMU.' }
$process.Refresh()
$initial = @{}
foreach ($thread in $process.Threads) { $initial[$thread.Id] = $thread.TotalProcessorTime.TotalSeconds }
$clock = [Diagnostics.Stopwatch]::StartNew()
$cpuStart = $process.CPU
Start-Sleep -Seconds 2
$process.Refresh()
$hot = @($process.Threads | ForEach-Object {
    if ($initial.ContainsKey($_.Id)) {
        [pscustomobject]@{ Id=$_.Id; Seconds=$_.TotalProcessorTime.TotalSeconds-$initial[$_.Id] }
    }
} | Sort-Object Seconds -Descending | Select-Object -First 4)
$modules = @($process.Modules | ForEach-Object {
    [pscustomobject]@{Name=$_.ModuleName;Base=$_.BaseAddress.ToInt64();End=$_.BaseAddress.ToInt64()+$_.ModuleMemorySize}
})
$handle = [QemuHostSample]::OpenProcess(0x410, $false, $QemuProcessId)
if ($handle -eq 0) { throw 'Cannot query QEMU memory regions.' }
$threads = @()
$samples = [Collections.Generic.List[object]]::new()
try {
    foreach ($entry in $hot) {
        $threadHandle = [QemuHostSample]::OpenThread(0x84A, $false, $entry.Id)
        if ($threadHandle -eq 0) { continue }
        $description = [IntPtr]::Zero
        $name = ''
        if ([QemuHostSample]::GetThreadDescription($threadHandle, [ref]$description) -eq 0) {
            $name = [Runtime.InteropServices.Marshal]::PtrToStringUni($description)
            [void][QemuHostSample]::LocalFree($description)
        }
        $threads += [pscustomobject]@{Id=$entry.Id;Name=$name;BaselineCpuSeconds=$entry.Seconds;Handle=$threadHandle}
    }
    if (!$threads.Count) { throw 'Cannot sample any QEMU threads.' }
    $random = [Random]::new()
    for ($round=0; $round -lt $Rounds; $round++) {
        foreach ($thread in $threads) {
            $caller = 0L
            $rip = [QemuHostSample]::InstructionPointer($thread.Handle, $handle,
                $FocusStart, $FocusEnd, $ReturnStackOffset, [ref]$caller)
            if (!$rip) { continue }
            $region = [QemuHostSample+Region]::new()
            $queried = [QemuHostSample]::VirtualQueryEx($handle, [IntPtr]::new($rip),
                [ref]$region, [UIntPtr]::new([Runtime.InteropServices.Marshal]::SizeOf($region)))
            $module = $modules | Where-Object {$rip -ge $_.Base -and $rip -lt $_.End} | Select-Object -First 1
            $category = if ($module) { $module.Name } elseif ($queried -ne 0 -and
                ($region.Protect -band 0xf0) -ne 0 -and $region.Type -eq 0x20000) {
                'private-executable (JIT candidate)'
            } else { 'other/unmapped' }
            $samples.Add([pscustomobject]@{
                seconds=[Math]::Round($clock.Elapsed.TotalSeconds,3);thread=$thread.Id;name=$thread.Name;
                rip=('0x{0:x}' -f $rip);category=$category;region=('0x{0:x}' -f $region.BaseAddress.ToInt64());
                regionBytes=$region.RegionSize.ToUInt64();protection=$region.Protect
                focusedCaller=('0x{0:x}' -f $caller)
            })
        }
        Start-Sleep -Milliseconds ($random.Next(80,121))
    }
    $process.Refresh()
    $result = @{
        processId=$QemuProcessId;executable=$process.Path;
        executableSha256=(Get-FileHash -LiteralPath $process.Path -Algorithm SHA256).Hash;
        processStartedAt=$process.StartTime.ToString('o');
        durationSeconds=$clock.Elapsed.TotalSeconds;
        averageCpuCores=($process.CPU-$cpuStart)/$clock.Elapsed.TotalSeconds;
        threads=@($threads | Select-Object Id,Name,BaselineCpuSeconds);
        modules=$modules;
        samples=$samples.ToArray();
        method='Wall-clock RIP snapshots of the four hottest threads; briefly suspended one thread at a time and always resumed. Not CPU-event-weighted; no function symbols in the installed QEMU.'
    }
    $result | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $Output -Encoding utf8
    $samples | Group-Object category | Sort-Object Count -Descending | Select-Object Count,Name
    [pscustomobject]@{AverageCpuCores=$result.averageCpuCores;Samples=$samples.Count;Output=$Output}
}
finally {
    foreach ($thread in $threads) { [void][QemuHostSample]::CloseHandle($thread.Handle) }
    [void][QemuHostSample]::CloseHandle($handle)
}
