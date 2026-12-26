# Times the two ways of opening Device Manager, from the guest's own interactive desktop.
#
#   A: Win+X (right-click Start) -> Device Manager        <- the slow path
#   B: start mmc.exe /s devmgmt.msc                        <- the baseline
#
# Run it from a PowerShell window on the desktop, not through the guest agent service
# (a service runs in session 0 and cannot send keys to the interactive session).
#
#   powershell -ExecutionPolicy Bypass -File measure_winx.ps1
#   powershell -ExecutionPolicy Bypass -File measure_winx.ps1 -Runs 8

param([int]$Runs = 5, [int]$DirectRuns = 3, [int]$TimeoutSec = 120)

$ErrorActionPreference = 'Continue'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Keys {
    /* INPUT on a 64-bit Windows: DWORD type, 4 bytes of padding, then the union. KEYBDINPUT
       inside it starts at offset 8 (its IntPtr forces the alignment), so wVk is at 8, not 4.
       Getting this wrong makes SendInput succeed and deliver nothing. */
    [StructLayout(LayoutKind.Explicit, Size = 40)]
    public struct INPUT {
        [FieldOffset(0)] public uint type;
        [FieldOffset(8)] public ushort wVk;
        [FieldOffset(10)] public ushort wScan;
        [FieldOffset(12)] public uint dwFlags;
        [FieldOffset(16)] public uint time;
        [FieldOffset(24)] public IntPtr dwExtraInfo;
    }
    public static int Size { get { return Marshal.SizeOf(typeof(INPUT)); } }
    [DllImport("user32.dll", SetLastError = true)]
    public static extern uint SendInput(uint n, INPUT[] p, int cb);
    const uint KEYUP = 2;
    static INPUT[] One(ushort vk, uint flags) {
        return new[] { new INPUT { type = 1, wVk = vk, dwFlags = flags } };
    }
    public static void Tap(ushort vk) {
        var seq = new[] {
            new INPUT { type = 1, wVk = vk },
            new INPUT { type = 1, wVk = vk, dwFlags = KEYUP } };
        SendInput((uint)seq.Length, seq, Marshal.SizeOf(typeof(INPUT)));
    }
    public static void Combo(ushort a, ushort b) {
        var seq = new[] {
            new INPUT { type = 1, wVk = a },
            new INPUT { type = 1, wVk = b },
            new INPUT { type = 1, wVk = b, dwFlags = KEYUP },
            new INPUT { type = 1, wVk = a, dwFlags = KEYUP } };
        SendInput((uint)seq.Length, seq, Marshal.SizeOf(typeof(INPUT)));
    }
}
'@

$VK_LWIN = 0x5B; $VK_X = 0x58; $VK_M = 0x4D
$VK_DOWN = 0x28; $VK_RETURN = 0x0D

if ([Keys]::Size -ne 40) {
    Write-Warning "INPUT 结构大小是 $([Keys]::Size)，预期 40；按键可能无效，先不要相信下面的时间。"
}
if (-not [Environment]::UserInteractive) {
    Write-Warning "当前不是交互式会话，SendInput 无法把按键送到桌面。请在桌面上的 PowerShell 窗口里运行。"
}

function Get-DeviceManagerWindow {
    Get-Process mmc -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 }
}

function Close-DeviceManager {
    Get-Process mmc -ErrorAction SilentlyContinue | ForEach-Object {
        try { $_.CloseMainWindow() | Out-Null } catch {}
    }
    Start-Sleep -Milliseconds 600
    Get-Process mmc -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 400
}

function Measure-Defender([scriptblock]$work) {
    $c0 = (Get-Process MsMpEng -ErrorAction SilentlyContinue).TotalProcessorTime.TotalSeconds
    $r = & $work
    $c1 = (Get-Process MsMpEng -ErrorAction SilentlyContinue).TotalProcessorTime.TotalSeconds
    [pscustomobject]@{ Result = $r; DefenderSec = [math]::Round(($c1 - $c0), 1) }
}

function Wait-Window([datetime]$since) {
    while ((((Get-Date) - $since).TotalSeconds) -lt $TimeoutSec) {
        $p = Get-DeviceManagerWindow
        if ($p) { return [math]::Round((((Get-Date) - $since).TotalSeconds), 2) }
        Start-Sleep -Milliseconds 50
    }
    return -1
}

function Open-ViaWinX {
    $t0 = Get-Date
    [Keys]::Combo($VK_LWIN, $VK_X)
    Start-Sleep -Milliseconds 350           # let the flyout build
    $menu = [math]::Round((((Get-Date) - $t0).TotalSeconds), 2)
    [Keys]::Tap($VK_M)                      # mnemonic for Device Manager
    Start-Sleep -Milliseconds 400
    if (-not (Get-Process mmc -ErrorAction SilentlyContinue)) {
        # No mnemonic on this UI language: fifth entry in the Win+X list.
        for ($i = 0; $i -lt 5; $i++) { [Keys]::Tap($VK_DOWN); Start-Sleep -Milliseconds 60 }
        [Keys]::Tap($VK_RETURN)
    }
    $total = Wait-Window $t0
    [pscustomobject]@{ MenuSec = $menu; TotalSec = $total }
}

function Open-Direct {
    $t0 = Get-Date
    Start-Process mmc.exe -ArgumentList '/s','devmgmt.msc' | Out-Null
    $total = Wait-Window $t0
    [pscustomobject]@{ MenuSec = 0; TotalSec = $total }
}

Write-Host "Win+X path: $Runs runs, direct path: $DirectRuns runs. Ctrl+C to stop." -ForegroundColor Cyan
$winx = @(); $direct = @()

for ($i = 1; $i -le $Runs; $i++) {
    Close-DeviceManager
    $m = Measure-Defender { Open-ViaWinX }
    $o = $m.Result
    Write-Host ("A{0}: total {1,6:N2}s  (menu {2:N2}s)  Defender {3:N1}s核时" -f $i, $o.TotalSec, $o.MenuSec, $m.DefenderSec)
    $winx += $o.TotalSec
    Start-Sleep -Seconds 2
}

for ($i = 1; $i -le $DirectRuns; $i++) {
    Close-DeviceManager
    $m = Measure-Defender { Open-Direct }
    $o = $m.Result
    Write-Host ("B{0}: total {1,6:N2}s                 Defender {2:N1}s核时" -f $i, $o.TotalSec, $m.DefenderSec)
    $direct += $o.TotalSec
    Start-Sleep -Seconds 2
}

Close-DeviceManager

$avgA = if ($winx.Count) { ($winx | Measure-Object -Average).Average } else { 0 }
$avgB = if ($direct.Count) { ($direct | Measure-Object -Average).Average } else { 0 }
Write-Host ""
Write-Host ("Win+X 平均 {0:N2}s   (min {1:N2} / max {2:N2})" -f $avgA, ($winx | Measure-Object -Minimum).Minimum, ($winx | Measure-Object -Maximum).Maximum)
Write-Host ("直接  平均 {0:N2}s   (min {1:N2} / max {2:N2})" -f $avgB, ($direct | Measure-Object -Minimum).Minimum, ($direct | Measure-Object -Maximum).Maximum)
if ($avgB -gt 0) {
    Write-Host ("Win+X 比直接启动慢 {0:N1} 倍" -f ($avgA / $avgB)) -ForegroundColor Yellow
}
Write-Host ""
Write-Host "同时打开 App 的自动采样，把这份时间与摘要里的峰值编译/重置次数对照："
Write-Host "  慢的那几次如果正好落在重置之后，说明是冷代码重建，不是菜单本身。"
