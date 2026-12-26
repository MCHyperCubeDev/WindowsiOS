param(
    [string]$NdkRoot = "$PSScriptRoot/../.cache/android/downloads/android-ndk-r30-windows/android-ndk-r30",
    [string]$Serial = 'adb-385885c-Q574D4._adb-tls-connect._tcp'
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$log = Join-Path $root 'build/android/neptune-real-buffer-roundtrip.log'
Start-Transcript -Path $log -Force | Out-Null
try {
Write-Host "Android ARM64 real Neptune buffer+fence roundtrip serial=$Serial"
$remote = '/data/local/tmp/windowsios-neptune-real-20261127'
$adb = Join-Path $root '.cache/android/sdk/platform-tools/adb.exe'
$clang = Join-Path $NdkRoot 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'
$target = Join-Path $root 'build/android/neptune-archive-test'
& $clang --target=aarch64-linux-android28 -O2 -Wall -Wextra -Werror `
    (Join-Path $root 'tests/test_android_neptune_archive.c') -o $target `
    '-Wl,-z,max-page-size=16384' -ldl 2>&1 | Out-Host
if ($LASTEXITCODE) { throw "Android ARM64 compile failed: $LASTEXITCODE" }
Write-Host 'PASS: Android ARM64 probe compiled with -Wall -Wextra -Werror'
& $adb -s $Serial shell "mkdir -p $remote" 2>&1 | Out-Host
if ($LASTEXITCODE) {
    & $adb -s $Serial shell "mkdir -p $remote" 2>&1 | Out-Host
    if ($LASTEXITCODE) { throw 'Unable to create isolated device directory after one retry' }
}
$package = & $adb -s $Serial shell 'pm path org.windowsios.android'
if ($LASTEXITCODE -or -not $package) { throw 'Installed app package is unavailable' }
$apk = ($package | Select-Object -First 1).Trim().Replace('package:', '')
$nativeDir = $apk.Substring(0, $apk.LastIndexOf('/')) + '/lib/arm64'
Write-Host "Installed package native directory: $nativeDir"
& $adb -s $Serial shell "ls $nativeDir"
if ($LASTEXITCODE) { throw 'Installed native library directory is unavailable' }
& $adb -s $Serial push $target "$remote/test_android_neptune_archive" | Out-Host
if ($LASTEXITCODE) { throw 'Push test executable failed' }
$libraries = @('libvkd3d-proton-d3d12.so', 'libvkd3d-proton-d3d12core.so', 'libdxgi.so', 'libd3d11.so',
               'libepoxy.so', 'libadrenotools.so', 'libvulkan_turnip.so', 'libhook_impl.so', 'libmain_hook.so')
foreach ($library in $libraries) {
    $source = Join-Path $root ".cache/android/gpu-install/lib/$library"
    if (-not (Test-Path $source)) { throw "Missing local backend: $source" }
    Write-Host "$library SHA256: $((Get-FileHash $source -Algorithm SHA256).Hash)"
    & $adb -s $Serial push $source "$remote/$library" | Out-Host
    if ($LASTEXITCODE) { throw "Push backend failed: $library" }
}
$loader = Join-Path $root 'build/android/native/libwindowsvulkan.so'
if (-not (Test-Path $loader)) { throw 'Missing built Android Vulkan loader' }
& $adb -s $Serial push $loader "$remote/libwindowsvulkan.so" | Out-Host
if ($LASTEXITCODE) { throw 'Push Vulkan loader failed' }
$renderer = Join-Path $root '.cache/android/gpu-install/lib/libvirglrenderer.so'
Write-Host "Renderer SHA256: $((Get-FileHash $renderer -Algorithm SHA256).Hash)"
& $adb -s $Serial push $renderer "$remote/libvirglrenderer.so" | Out-Host
if ($LASTEXITCODE) { throw 'Push renderer failed' }
$envCmd = "cd $remote; chmod 700 test_android_neptune_archive; " +
          "export LD_LIBRARY_PATH=${remote}:$nativeDir; export VIRGL_LOG_LEVEL=debug; " +
          "export NPT_D3D12_LIBRARY_PATH=$remote/libvkd3d-proton-d3d12.so; " +
          "export NPT_D3D11_LIBRARY_PATH=$remote/libd3d11.so; export NPT_DXGI_LIBRARY_PATH=$remote/libdxgi.so; " +
          './test_android_neptune_archive buffer && ./test_android_neptune_archive buffer-import && ./test_android_neptune_archive && ./test_android_neptune_archive import'
& $adb -s $Serial shell $envCmd 2>&1 | Out-Host
$code = $LASTEXITCODE
Write-Host "remote_exit=$code"
if ($code) { throw "remote test failed: $code" }
} catch {
    Write-Host "FAIL: $($_.Exception.Message)"
    throw
} finally {
    Stop-Transcript | Out-Null
}
exit $code
