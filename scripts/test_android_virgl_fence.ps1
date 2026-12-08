param(
    [Parameter(Mandatory = $true)][string]$Serial,
    [int]$AdbPort = 5038
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$cache = Join-Path $projectRoot '.cache/android'
$source = Join-Path $cache 'downloads/utm-virglrenderer'
$build = Join-Path $cache 'gpu-build/virglrenderer'
$clang = Join-Path $cache 'downloads/android-ndk-r30-windows/android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'
$adb = Join-Path $cache 'sdk/platform-tools/adb.exe'
$output = Join-Path $projectRoot 'build/android/test_virgl_fence'

& $clang --target=aarch64-linux-android28 -std=gnu11 -O2 -g -Wall -Wextra `
    -D_FILE_OFFSET_BITS=64 -DHAVE_CONFIG_H -imacros "$build/config.h" `
    "-I$build" "-I$build/src" "-I$source/src" "-I$source/src/mesa" "-I$source/src/mesa/compat" `
    (Join-Path $projectRoot 'tests/test_virgl_fence.c') "$source/src/virgl_fence.c" `
    "$build/src/mesa/libmesa.a" -llog -lm -o $output
if ($LASTEXITCODE) { throw 'Fence lifecycle regression build failed.' }
& $adb -P $AdbPort -s $Serial push $output /data/local/tmp/test_virgl_fence
if ($LASTEXITCODE) { throw 'Cannot upload fence lifecycle regression.' }
& $adb -P $AdbPort -s $Serial shell chmod 755 /data/local/tmp/test_virgl_fence
if ($LASTEXITCODE) { throw 'Cannot make fence lifecycle regression executable.' }
& $adb -P $AdbPort -s $Serial shell /data/local/tmp/test_virgl_fence
if ($LASTEXITCODE) { throw 'Fence lifecycle regression failed on Android.' }
