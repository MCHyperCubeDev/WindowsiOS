param(
    [string]$Serial,
    [int]$AdbPort = 5038,
    [switch]$StopRunning,
    [switch]$Install,
    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent

function Find-UiCenter {
    param([xml]$Document, [string]$ResourceId)
    $nodes = @($Document.SelectNodes('//node') | Where-Object {
        $_.'resource-id' -eq $ResourceId -and $_.enabled -eq 'true' -and $_.clickable -eq 'true'
    })
    if ($nodes.Count -ne 1 -or $nodes[0].bounds -notmatch '^\[(\d+),(\d+)\]\[(\d+),(\d+)\]$') {
        throw "Expected one visible, enabled button: $ResourceId"
    }
    $left, $top, $right, $bottom = $Matches[1..4] | ForEach-Object { [int]$_ }
    if ($right -le $left -or $bottom -le $top) { throw 'Button is outside the visible layout.' }
    return @([int](($left + $right) / 2), [int](($top + $bottom) / 2))
}

if ($SelfTest) {
    [xml]$fixture = '<hierarchy><node resource-id="start" clickable="true" enabled="true" bounds="[10,20][110,80]"/></hierarchy>'
    $center = Find-UiCenter $fixture 'start'
    if ($center[0] -ne 60 -or $center[1] -ne 50) { throw 'UI center self-test failed.' }
    foreach ($invalid in @('missing', 'disabled', 'duplicate', 'empty')) {
        [xml]$fixture = switch ($invalid) {
            'missing' { '<hierarchy/>' }
            'disabled' { '<hierarchy><node resource-id="start" clickable="true" enabled="false" bounds="[10,20][110,80]"/></hierarchy>' }
            'duplicate' { '<hierarchy><node resource-id="start" clickable="true" enabled="true" bounds="[10,20][110,80]"/><node resource-id="start" clickable="true" enabled="true" bounds="[10,20][110,80]"/></hierarchy>' }
            'empty' { '<hierarchy><node resource-id="start" clickable="true" enabled="true" bounds="[0,0][0,0]"/></hierarchy>' }
        }
        $rejected = $false
        try { Find-UiCenter $fixture 'start' | Out-Null } catch { $rejected = $true }
        if (-not $rejected) { throw "UI self-test accepted $invalid." }
    }
    Write-Host 'PASS: boot UI selection rejects missing, disabled, duplicate and invisible buttons.'
    return
}

$adb = Join-Path $projectRoot '.cache\android\sdk\platform-tools\adb.exe'
$env:ANDROID_USER_HOME = Join-Path $projectRoot '.cache\android\android-user'
$env:ADB_VENDOR_KEYS = Join-Path $env:ANDROID_USER_HOME 'adbkey'
$evidence = Join-Path $projectRoot ('build\android\boot-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force -Path $evidence | Out-Null

function Invoke-Adb {
    param([string[]]$Arguments, [switch]$AllowMissing)
    $output = & $adb -P $AdbPort -s $Serial @Arguments
    if ($LASTEXITCODE -ne 0 -and -not ($AllowMissing -and $LASTEXITCODE -eq 1)) {
        throw "ADB failed: $($Arguments -join ' ')"
    }
    return $output
}

function Get-Ui {
    Invoke-Adb @('shell', 'uiautomator dump /data/local/tmp/windowsios-ui.xml') | Out-Null
    return [xml]((Invoke-Adb @('shell', 'cat /data/local/tmp/windowsios-ui.xml')) -join "`n")
}

function Save-Screen {
    param([string]$Name)
    Invoke-Adb @('shell', 'screencap -p /data/local/tmp/windowsios-boot.png') | Out-Null
    Invoke-Adb @('pull', '/data/local/tmp/windowsios-boot.png', (Join-Path $evidence "$Name.png")) | Out-Null
}

if (-not $Serial) {
    $devices = @(& $adb -P $AdbPort devices)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot list ADB devices.' }
    $connected = @($devices | ForEach-Object { if ($_ -match '^(.+)\tdevice\s*$') { $Matches[1] } })
    if ($connected.Count -ne 1) { throw 'Connect exactly one device or specify -Serial.' }
    $Serial = $connected[0]
}
$vmPid = (Invoke-Adb @('shell', 'pidof org.windowsios.android:vm') -AllowMissing) -join ''
if ($vmPid) {
    if (-not $StopRunning) { throw 'VM is running. Use -StopRunning to stop through the UI and save disks first.' }
    Invoke-Adb @('logcat', '-d', '-b', 'all', "--pid=$vmPid") |
        Set-Content -LiteralPath (Join-Path $evidence 'previous-logcat.txt')
    Invoke-Adb @('shell', 'dumpsys activity activities') |
        Set-Content -LiteralPath (Join-Path $evidence 'previous-activity.txt')
    if (-not (Select-String -LiteralPath (Join-Path $evidence 'previous-activity.txt') -Pattern 'topResumedActivity=.*org.windowsios.android/.VmActivity')) {
        throw 'The running VM is not foreground. Refusing to send navigation keys to another app.'
    }
    Invoke-Adb @('shell', 'input keyevent 4') | Out-Null
    $dialog = Get-Ui
    if (-not ($dialog.SelectNodes('//node') | Where-Object { $_.text -match '^\u505c\u6b62\u865a\u62df\u673a\uff1f$' })) {
        throw 'VM stop confirmation was not shown. No installation attempted.'
    }
    $center = Find-UiCenter $dialog 'android:id/button1'
    Invoke-Adb @('shell', "input tap $($center[0]) $($center[1])") | Out-Null
    $wait = [Diagnostics.Stopwatch]::StartNew()
    while ((Invoke-Adb @('shell', 'pidof org.windowsios.android:vm') -AllowMissing) -and $wait.Elapsed.TotalSeconds -lt 30) {
        Start-Sleep -Milliseconds 500
    }
    $stopLog = (Invoke-Adb @('logcat', '-d', '-b', 'all', "--pid=$vmPid", '-s', 'WindowsARM64')) -join "`n"
    Set-Content -LiteralPath (Join-Path $evidence 'stop-logcat.txt') -Value $stopLog
    if ((Invoke-Adb @('shell', 'pidof org.windowsios.android:vm') -AllowMissing) -or
        $stopLog -notmatch '\u865a\u62df\u673a\u5df2\u505c\u6b62\uff0c\u78c1\u76d8\u6570\u636e\u5df2\u4fdd\u5b58') {
        throw 'VM stop/save was not confirmed. No installation attempted.'
    }
}
if ($Install) { & (Join-Path $PSScriptRoot 'test_android_device.ps1') -Serial $Serial -AdbPort $AdbPort -Install }
Invoke-Adb @('shell', 'am start -W -n org.windowsios.android/.MainActivity') | Out-Null
$center = Find-UiCenter (Get-Ui) 'org.windowsios.android:id/start_windows'
Invoke-Adb @('shell', 'cat /proc/meminfo') | Set-Content -LiteralPath (Join-Path $evidence 'memory-before.txt')
Invoke-Adb @('shell', 'ls -l /sdcard/Android/data/org.windowsios.android/files/vm') |
    Set-Content -LiteralPath (Join-Path $evidence 'files-before.txt')
$record = Start-Process -FilePath $adb -ArgumentList @('-P', "$AdbPort", '-s', "`"$Serial`"",
    'shell', 'screenrecord --size 720x1600 --bit-rate 1000000 --time-limit 125 /data/local/tmp/windowsios-boot.mp4') `
    -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $evidence 'record-stdout.txt') `
    -RedirectStandardError (Join-Path $evidence 'record-stderr.txt')
$null = $record.Handle
Start-Sleep -Milliseconds 500
$result = [ordered]@{ outcome = 'INCOMPLETE'; deadlineSeconds = 120; serial = $Serial; startUtc = [DateTime]::UtcNow.ToString('o'); samples = @() }
$timer = [Diagnostics.Stopwatch]::StartNew()
try {
    Invoke-Adb @('shell', "input tap $($center[0]) $($center[1])") | Out-Null
    $vmPid = ''
    for ($sample = 0; $sample -le 12; $sample++) {
        $remaining = $sample * 10 - $timer.Elapsed.TotalSeconds
        if ($remaining -gt 0) { Start-Sleep -Milliseconds ([int]($remaining * 1000)) }
        $elapsed = $timer.Elapsed.TotalSeconds
        Save-Screen ('frame-{0:D3}' -f ($sample * 10))
        $vmPid = (Invoke-Adb @('shell', 'pidof org.windowsios.android:vm') -AllowMissing) -join ''
        $result.samples += [ordered]@{ seconds = [math]::Round($elapsed, 3); pid = $vmPid }
        if (-not $vmPid) { $result.outcome = 'FAIL_VM_EXITED'; break }
        Invoke-Adb @('shell', "ps -T -p $vmPid -o PID,TID,PCPU,TIME,NAME; cat /proc/meminfo; dumpsys meminfo org.windowsios.android:vm") |
            Set-Content -LiteralPath (Join-Path $evidence ('metrics-{0:D3}.txt' -f ($sample * 10)))
        Write-Host ("Boot capture: {0:F1}s / 120s, VM PID {1}" -f $elapsed, $vmPid)
    }
    if ($result.outcome -eq 'INCOMPLETE') { $result.outcome = 'REVIEW_REQUIRED' }
    Invoke-Adb @('logcat', '-d', '-b', 'all', "--pid=$vmPid") |
        Set-Content -LiteralPath (Join-Path $evidence 'boot-logcat.txt')
    foreach ($name in @('serial.log', 'vm-debug.log')) {
        Invoke-Adb @('pull', "/sdcard/Android/data/org.windowsios.android/files/vm/$name", (Join-Path $evidence $name)) | Out-Null
    }
} finally {
    $result.elapsedSeconds = [math]::Round($timer.Elapsed.TotalSeconds, 3)
    $result | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $evidence 'result.json')
    Write-Host "Evidence: $evidence"
}
if (-not $record.WaitForExit(15000)) { throw 'Screen recording did not finish; VM was not force-stopped.' }
$record.Refresh()
if ($record.ExitCode -ne 0) { throw 'Screen recording failed. Do not infer a spinner pass from screenshots alone.' }
Invoke-Adb @('pull', '/data/local/tmp/windowsios-boot.mp4', (Join-Path $evidence 'boot.mp4')) | Out-Null
Write-Host 'Review the recording for a Windows spinner before 120s; frame changes or a static logo are not PASS.'
