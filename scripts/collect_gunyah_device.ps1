param(
    [string]$Adb = "$PSScriptRoot/../.cache/android/sdk/platform-tools/adb.exe",
    [int]$Port = 5038,
    [string]$Serial,
    [string]$Output = "$PSScriptRoot/../build/android/gunyah-device"
)

# Read-only host/Root facts. No APK, modules, sysctls, VM start or disk writes on device.
$ErrorActionPreference = 'Stop'
$adbArgs = @('-P', "$Port")
if ($Serial) { $adbArgs += @('-s', $Serial) }
$state = & $Adb @adbArgs get-state 2>&1
if ($LASTEXITCODE -ne 0 -or ($state -join '').Trim() -ne 'device') {
    throw "No selected Android device is connected on ADB port $Port. Connect a device first."
}
New-Item -ItemType Directory -Force -Path $Output | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$report = Join-Path $Output "gunyah-facts-$stamp.txt"
$commands = @(
    'id; id -Z; uname -a',
    'getprop ro.product.manufacturer; getprop ro.product.model; getprop ro.soc.model; getprop ro.build.fingerprint',
    'ls -l /dev/gunyah /dev/kvm /dev/gzvm 2>/dev/null; cat /proc/self/limits',
    'cat /proc/meminfo; cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null',
    'ls -l /dev/gunyah_share /dev/gh_pinprobe 2>/dev/null; cat /proc/modules'
)
"Read-only Gunyah facts. Root authorization may be requested. No VM is started." | Set-Content -LiteralPath $report -Encoding utf8
foreach ($command in $commands) {
    # Each command is a fixed literal above with no single quote. Quote it for
    # the device shell so every read runs inside the su invocation.
    $deviceCommand = "su -c '$command'"
    $result = & $Adb @adbArgs shell $deviceCommand 2>&1
    "`nCOMMAND: $command`nEXIT: $LASTEXITCODE`n$($result -join "`n")" | Add-Content -LiteralPath $report -Encoding utf8
}
Write-Output "Saved: $report"
Write-Output 'This report does not prove Gunyah ABI, memory registration, firmware or Windows boot compatibility.'
