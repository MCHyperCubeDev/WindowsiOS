if (-not ('Keys' -as [type])) {
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Keys {
    /* INPUT on 64-bit Windows: DWORD type, 4 bytes padding, then the union. KEYBDINPUT
       starts at offset 8 (its IntPtr sets the alignment). Wrong offsets make SendInput
       succeed and deliver nothing. */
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
    const uint UP = 2;
    public static void Tap(ushort vk) {
        var s = new[] { new INPUT { type = 1, wVk = vk }, new INPUT { type = 1, wVk = vk, dwFlags = UP } };
        SendInput((uint)s.Length, s, Marshal.SizeOf(typeof(INPUT)));
    }
    public static void Combo(ushort a, ushort b) {
        var s = new[] { new INPUT { type = 1, wVk = a }, new INPUT { type = 1, wVk = b },
                        new INPUT { type = 1, wVk = b, dwFlags = UP }, new INPUT { type = 1, wVk = a, dwFlags = UP } };
        SendInput((uint)s.Length, s, Marshal.SizeOf(typeof(INPUT)));
    }
}
'@
}
$LW=0x5B; $XX=0x58; $MM=0x4D; $DN=0x28; $RT=0x0D
function Get-DM { Get-Process mmc -EA SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } }
function Clr-DM {
    Get-Process mmc -EA SilentlyContinue | ForEach-Object { try { $_.CloseMainWindow() } catch {} }
    Start-Sleep -Milliseconds 500
    Get-Process mmc -EA SilentlyContinue | Stop-Process -Force -EA SilentlyContinue
    Start-Sleep -Milliseconds 400
}
function Wait-DM([datetime]$t0, [int]$to=120) {
    while (((Get-Date)-$t0).TotalSeconds -lt $to) {
        if (Get-DM) { return [math]::Round(((Get-Date)-$t0).TotalSeconds,2) }
        Start-Sleep -Milliseconds 50
    }
    return -1
}
function Run-A {
    $t0 = Get-Date
    [Keys]::Combo($LW,$XX)
    Start-Sleep -Milliseconds 350
    $menu = [math]::Round(((Get-Date)-$t0).TotalSeconds,2)
    [Keys]::Tap($MM)
    Start-Sleep -Milliseconds 400
    if (-not (Get-Process mmc -EA SilentlyContinue)) {
        for ($i=0; $i -lt 5; $i++) { [Keys]::Tap($DN); Start-Sleep -Milliseconds 60 }
        [Keys]::Tap($RT)
    }
    $t = Wait-DM $t0
    return [pscustomobject]@{ Menu=$menu; Total=$t }
}
function Run-B {
    $t0 = Get-Date
    Start-Process mmc.exe -ArgumentList '/s','devmgmt.msc' | Out-Null
    return [pscustomobject]@{ Menu=0; Total=(Wait-DM $t0) }
}

if ([Keys]::Size -ne 40) { Write-Warning "INPUT size $([Keys]::Size), expected 40: keys may not arrive" }
Write-Host "A = Win+X path, B = direct launch; each run closes mmc first." -ForegroundColor Cyan
$a=@(); $b=@()
foreach ($i in 1..5) { Clr-DM; $o = Run-A; Write-Host ("A{0}: {1,6:N2}s (menu {2:N2}s)" -f $i, $o.Total, $o.Menu); $a += $o.Total; Start-Sleep 2 }
foreach ($i in 1..3) { Clr-DM; $o = Run-B; Write-Host ("B{0}: {1,6:N2}s" -f $i, $o.Total); $b += $o.Total; Start-Sleep 2 }
Clr-DM
$avgA = ($a | Measure-Object -Average).Average
$avgB = ($b | Measure-Object -Average).Average
Write-Host ("`nWin+X avg {0:N2}s (min {1:N2} max {2:N2})" -f $avgA, ($a|Measure-Object -Minimum).Minimum, ($a|Measure-Object -Maximum).Maximum)
Write-Host   ("Direct avg {0:N2}s (min {1:N2} max {2:N2})" -f $avgB, ($b|Measure-Object -Minimum).Minimum, ($b|Measure-Object -Maximum).Maximum)
if ($avgB -gt 0) { Write-Host ("Win+X is {0:N1}x the direct path" -f ($avgA/$avgB)) -ForegroundColor Yellow }
