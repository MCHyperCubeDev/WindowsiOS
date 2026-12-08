param(
    [string]$Serial = '385885c',
    [ValidateRange(1, 65535)][int]$Port = 5038,
    [string]$Package = 'com.antutu.ABenchMark',
    [switch]$Headless,
    [int]$MonitorProcessId = 0,
    [int]$DisplayId = -1
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$adb = Join-Path $root '.cache/android/sdk/platform-tools/adb.exe'
$adbArgs = @('-P', "$Port", '-s', $Serial)
$out = Join-Path $root 'build/android'
$wakeLock = 'windowsios_preview'

if ($MonitorProcessId) {
    $preview = Get-Process -Id $MonitorProcessId -ErrorAction Stop
    if ($preview.ProcessName -ne 'scrcpy') { throw 'The monitored process must be scrcpy.' }
    if ($DisplayId -lt 0) {
        $startupDeadline = [DateTime]::UtcNow.AddSeconds(15)
        do {
            $displayLog = Get-Content -LiteralPath (Join-Path $out 'home-virtual-display.log') -Raw -ErrorAction SilentlyContinue
            if ($displayLog -match 'New display:.*\(id=(\d+)\)') {
                $DisplayId = [int]$Matches[1]
                break
            }
            if ($preview.WaitForExit(500)) { throw 'The preview exited before creating its display.' }
        } while ([DateTime]::UtcNow -lt $startupDeadline)
    }
    if ($DisplayId -lt 1) { throw 'No secondary display was created.' }
    try {
        & $adb @adbArgs shell cmd power set-wakelock acquire -d $DisplayId SCREEN_BRIGHT_WAKE_LOCK
        if ($LASTEXITCODE) { throw 'Cannot keep the virtual display awake.' }
        do {
            & $adb @adbArgs shell "su -c 'echo $wakeLock 45000000000 > /sys/power/wake_lock'"
            if ($LASTEXITCODE) { throw 'Cannot refresh the temporary preview wake lock.' }
        } while (-not $preview.WaitForExit(20000))
    } finally {
        & $adb @adbArgs shell cmd power set-wakelock release -d $DisplayId SCREEN_BRIGHT_WAKE_LOCK
        & $adb @adbArgs shell "su -c 'echo $wakeLock > /sys/power/wake_unlock'"
    }
    return
}

$scrcpy = Get-ChildItem -LiteralPath (Join-Path $root '.cache/android/tools') -Filter scrcpy.exe -Recurse |
    Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $scrcpy) { throw 'Download the official scrcpy Windows archive into .cache/android/tools first.' }
if ($Serial -notmatch '^[A-Za-z0-9._:-]+$' -or $Package -notmatch '^[A-Za-z][A-Za-z0-9_.]+$') {
    throw 'Invalid device serial or package.'
}
& $adb @adbArgs get-state
if ($LASTEXITCODE) { throw 'The selected wired ADB device is unavailable.' }
New-Item -ItemType Directory -Path $out -Force | Out-Null
$env:ADB = $adb
$env:ADB_SERVER_SOCKET = "tcp:127.0.0.1:$Port"
$env:ANDROID_ADB_SERVER_PORT = "$Port"
$previewArgs = @(
    "--serial=$Serial", '--new-display=1080x2160/420',
    '--no-vd-system-decorations', '--no-audio', '--no-power-on', '--no-control',
    '--window-title=WindowsiOS-Compose', '--window-height=900', '--window-x=100', '--window-y=40',
    '--max-fps=60'
)
if ($Headless) { $previewArgs += '--no-window' }
$preview = Start-Process -FilePath $scrcpy -ArgumentList $previewArgs `
    -WorkingDirectory (Split-Path $scrcpy -Parent) -WindowStyle Hidden -PassThru `
    -RedirectStandardOutput (Join-Path $out 'home-virtual-display.log') `
    -RedirectStandardError (Join-Path $out 'home-virtual-display-error.log')
$deadline = [DateTime]::UtcNow.AddSeconds(15)
do {
    $startupLog = Get-Content -LiteralPath (Join-Path $out 'home-virtual-display.log') -Raw -ErrorAction SilentlyContinue
    if ($startupLog -match 'New display:.*\(id=(\d+)\)') {
        $DisplayId = [int]$Matches[1]
        break
    }
    if ($preview.WaitForExit(500)) {
        throw "Preview failed: $(Get-Content -LiteralPath (Join-Path $out 'home-virtual-display-error.log') -Raw)"
    }
} while ([DateTime]::UtcNow -lt $deadline)
if ($DisplayId -lt 1) {
    Stop-Process -Id $preview.Id -ErrorAction SilentlyContinue
    throw 'A secondary display was not created.'
}
& $adb @adbArgs shell am start --display $DisplayId -W -n "$Package/org.windowsios.android.MainActivity"
if ($LASTEXITCODE) {
    Stop-Process -Id $preview.Id -ErrorAction SilentlyContinue
    throw 'Cannot open the UI on the secondary display.'
}
$shell = (Get-Process -Id $PID).Path
$arguments = @('-NoProfile', '-File', "`"$PSCommandPath`"", '-Serial', $Serial,
    '-Port', "$Port", '-MonitorProcessId', "$($preview.Id)", '-DisplayId', "$DisplayId")
Start-Process -FilePath $shell -ArgumentList $arguments -WindowStyle Hidden |
    Out-Null
Write-Host "Read-only preview started (PID $($preview.Id), display $DisplayId); ADB input must specify -d $DisplayId."
