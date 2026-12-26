param(
    [string]$PairAddress,
    [string]$ConnectAddress,
    [string]$Serial,
    [string]$AdbPath,
    [int]$AdbPort = 5038,
    [switch]$Install,
    [switch]$RunCoreTest,
    [switch]$RunGpuTest
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$cacheRoot = Join-Path $projectRoot '.cache\android'
$evidence = Join-Path $projectRoot ('build\android\device-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force -Path $evidence, (Join-Path $cacheRoot 'tmp'), (Join-Path $cacheRoot 'home') | Out-Null
$env:TEMP = Join-Path $cacheRoot 'tmp'
$env:TMP = $env:TEMP
$env:ANDROID_USER_HOME = Join-Path $cacheRoot 'android-user'
$env:ANDROID_SDK_HOME = Join-Path $cacheRoot 'home'
$defaultAdbKey = Join-Path $env:USERPROFILE '.android\adbkey'
$env:ADB_VENDOR_KEYS = if (Test-Path -LiteralPath $defaultAdbKey) {
    $defaultAdbKey
} else {
    Join-Path $env:ANDROID_USER_HOME 'adbkey'
}
New-Item -ItemType Directory -Force -Path $env:ANDROID_USER_HOME | Out-Null
if (-not $AdbPath) { $AdbPath = Join-Path $cacheRoot 'sdk\platform-tools\adb.exe' }
if (-not (Test-Path -LiteralPath $AdbPath)) {
    $command = Get-Command adb.exe -ErrorAction SilentlyContinue
    if ($command) { $AdbPath = $command.Source }
    else { throw "ADB not found. Extract platform-tools into $(Join-Path $cacheRoot 'sdk\platform-tools')." }
}

function Invoke-Adb {
    param([string[]]$Arguments)
    & $AdbPath -P $AdbPort @Arguments
    if ($LASTEXITCODE -ne 0) { throw "ADB failed: $($Arguments -join ' ')" }
}

if ($PairAddress) { Invoke-Adb @('pair', $PairAddress) }
if ($ConnectAddress) { Invoke-Adb @('connect', $ConnectAddress) }
Invoke-Adb @('devices', '-l')
if (-not $Serial) {
    $devices = @(& $AdbPath -P $AdbPort devices)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot list ADB devices.' }
    $connected = @($devices | ForEach-Object {
        if ($_ -match '^(.+)\tdevice\s*$') { $Matches[1] }
    })
    if ($connected.Count -ne 1) { throw 'Connect one device or specify -Serial explicitly.' }
    $Serial = $connected[0]
}
$target = @('-P', "$AdbPort", '-s', $Serial)
foreach ($property in @('ro.product.model', 'ro.soc.model', 'ro.board.platform', 'ro.product.cpu.abilist',
    'ro.build.version.release', 'ro.build.version.sdk')) {
    $value = & $AdbPath @target shell getprop $property
    if ($LASTEXITCODE -ne 0) { throw "Cannot read $property." }
    "$property=$value" | Tee-Object -FilePath (Join-Path $evidence 'device.txt') -Append
}
& $AdbPath @target shell cat /proc/meminfo | Set-Content -LiteralPath (Join-Path $evidence 'meminfo.txt')
if ($LASTEXITCODE -ne 0) { throw 'Cannot read device memory information.' }
& $AdbPath @target shell getconf PAGESIZE | Set-Content -LiteralPath (Join-Path $evidence 'pagesize.txt')
if ($LASTEXITCODE -ne 0) { throw 'Cannot read host page size.' }

if ($RunCoreTest) {
    $test = Join-Path $projectRoot 'build\android\native\android_core_test'
    if (-not (Test-Path -LiteralPath $test)) { throw 'Build android_core_test first.' }
    $library = Join-Path $projectRoot 'build\android\native\libwindowsandroid.so'
    if (-not (Test-Path -LiteralPath $library)) { throw 'Build libwindowsandroid.so first.' }
    Invoke-Adb (@('-s', $Serial) + @('shell', 'mkdir', '-p', '/data/local/tmp/windowsios'))
    Invoke-Adb (@('-s', $Serial) + @('push', $test, '/data/local/tmp/windowsios/android_core_test'))
    Invoke-Adb (@('-s', $Serial) + @('push', $library, '/data/local/tmp/windowsios/libwindowsandroid.so'))
    Invoke-Adb (@('-s', $Serial) + @('shell', 'chmod', '700', '/data/local/tmp/windowsios/android_core_test'))
    & $AdbPath @target shell env LD_LIBRARY_PATH=/data/local/tmp/windowsios /data/local/tmp/windowsios/android_core_test 2>&1 |
        Tee-Object -FilePath (Join-Path $evidence 'core-test.txt')
    if ($LASTEXITCODE -ne 0) { throw "Core self-test failed. See $evidence." }
}
if ($RunGpuTest) {
    $test = Join-Path $projectRoot 'build\android\native\android_gpu_test'
    if (-not (Test-Path -LiteralPath $test)) { throw 'Build android_gpu_test first.' }
    $gpuInstall = Join-Path $cacheRoot 'gpu-install\lib'
    $gpuLibraries = @(
        'libadrenotools.so',
        'libhook_impl.so',
        'libmain_hook.so',
        'libvulkan_turnip.so',
        'libd3d11.so',
        'libdxgi.so',
        'libepoxy.so',
        'libvirglrenderer.so',
        'libvkd3d-proton-d3d12.so',
        'libvkd3d-proton-d3d12core.so'
    )
    $missingGpuLibraries = @($gpuLibraries | Where-Object {
        -not (Test-Path -LiteralPath (Join-Path $gpuInstall $_))
    })
    if ($missingGpuLibraries.Count) {
        throw "Android GPU libraries are missing from ${gpuInstall}: $($missingGpuLibraries -join ', ')"
    }
    Invoke-Adb (@('-s', $Serial) + @('shell', 'mkdir', '-p', '/data/local/tmp/windowsios'))
    Invoke-Adb (@('-s', $Serial) + @('push', $test, '/data/local/tmp/windowsios/android_gpu_test'))
    Invoke-Adb (@('-s', $Serial) + @('push',
        (Join-Path $projectRoot 'build/android/native/libwindowsvulkan.so'),
        '/data/local/tmp/windowsios/libwindowsvulkan.so'))
    foreach ($gpuLibrary in $gpuLibraries) {
        Invoke-Adb (@('-s', $Serial) + @('push',
            (Join-Path $gpuInstall $gpuLibrary),
            "/data/local/tmp/windowsios/$gpuLibrary"))
    }
    Invoke-Adb (@('-s', $Serial) + @('shell', 'chmod', '700', '/data/local/tmp/windowsios/android_gpu_test'))
    & $AdbPath @target shell env LD_LIBRARY_PATH=/data/local/tmp/windowsios /data/local/tmp/windowsios/android_gpu_test 2>&1 |
        Tee-Object -FilePath (Join-Path $evidence 'gpu-test.txt')
    if ($LASTEXITCODE -ne 0) { throw "Android GPU smoke test failed. See $evidence." }
}
if ($Install) {
    $runningVm = & $AdbPath @target shell pidof org.windowsios.android:vm
    if ($runningVm) { throw 'Stop the VM through its UI and wait for disk saving before installing an APK.' }
    if ($LASTEXITCODE -notin @(0, 1)) { throw 'Cannot verify that the VM has stopped.' }
    $apk = Join-Path $projectRoot 'build\android\windows-arm64-debug.apk'
    if (-not (Test-Path -LiteralPath $apk)) { throw 'Build the APK first.' }
    Invoke-Adb (@('-s', $Serial) + @('install', '-r', $apk))
    Invoke-Adb (@('-s', $Serial) + @('shell', 'am', 'start', '-W', '-n', 'org.windowsios.android/.MainActivity'))
    $logs = @(& $AdbPath @target logcat -d -t 500 'WindowsARM64:I' 'WindowsUEFI:I' 'AndroidRuntime:E' 'DEBUG:F' '*:S')
    if ($LASTEXITCODE -ne 0) { throw 'Cannot collect app logs.' }
    [System.IO.File]::WriteAllText((Join-Path $evidence 'logcat.txt'), ($logs -join [Environment]::NewLine))
    Invoke-Adb (@('-s', $Serial) + @('shell', 'screencap', '-p', '/data/local/tmp/windowsios-screen.png'))
    Invoke-Adb (@('-s', $Serial) + @('pull', '/data/local/tmp/windowsios-screen.png', (Join-Path $evidence 'screen.png')))
}
Write-Host "Evidence: $evidence"
