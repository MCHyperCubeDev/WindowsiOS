param(
    [string]$Serial = 'adb-385885c-Q574D4._adb-tls-connect._tcp',
    [string]$Package = 'com.antutu.ABenchMark',
    [ValidateRange(1, 65535)]
    [int]$Port = 5037,
    [switch]$CompileOnly
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$source = Join-Path $root '.cache/android/downloads/utm-virglrenderer'
$build = Join-Path $root '.cache/android/gpu-build/virglrenderer'
$out = Join-Path $root 'build/android/neptune-d3d11-checkpoint'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$clang = Join-Path $root '.cache/android/downloads/android-ndk-r30-windows/android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'
$adb = Join-Path $root '.cache/android/sdk/platform-tools/adb.exe'
$adbArguments = @('-P', "$Port")
$target = Join-Path $out 'test_d3d11_checkpoint'
$logName = if ($CompileOnly) { 'compile.log' } else { 'test.log' }
Start-Transcript -Path (Join-Path $out $logName) -Force | Out-Null
try {
    $msvc = 'C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.50.35717'
    $sdk = 'C:/Program Files (x86)/Windows Kits/10'
    $sdkVersion = '10.0.26100.0'
    $env:INCLUDE = "$msvc/include;$sdk/Include/$sdkVersion/ucrt;$sdk/Include/$sdkVersion/um;$sdk/Include/$sdkVersion/shared"
    $env:LIB = "$msvc/lib/x64;$sdk/Lib/$sdkVersion/ucrt/x64;$sdk/Lib/$sdkVersion/um/x64"
    $generator = Join-Path $out 'generate_shaders.exe'
    & "$msvc/bin/Hostx64/x64/cl.exe" /nologo /W4 /WX /O2 /MT "$root/tests/generate_checkpoint_shaders.c" "/Fo:$out/generate_shaders.obj" "/Fe:$generator" /link d3dcompiler.lib
    if ($LASTEXITCODE) { throw 'Checkpoint shader fixture generator compile failed' }
    & $generator "$out/checkpoint_shaders.h"
    if ($LASTEXITCODE) { throw 'Checkpoint shader fixture compilation failed' }
    $arguments = @('--target=aarch64-linux-android28', '-O1', '-g', '-std=gnu11',
        '-DHAVE_CONFIG_H', '-imacros', "$build/config.h", '-ffunction-sections',
        '-fdata-sections', '-Wno-unused-parameter', '-Wno-missing-field-initializers',
        '-Werror=implicit-function-declaration', '-Werror=incompatible-pointer-types')
    foreach ($include in @($out, $build, "$build/src", "$source/src", "$source/src/mesa",
        "$source/src/mesa/compat", "$source/src/mesa/pipe", "$source/src/gallium/include",
        "$source/src/gallium/auxiliary", "$source/src/neptune",
        "$source/subprojects/directx-native/include")) { $arguments += "-I$include" }
    $arguments += @("$root/tests/test_android_neptune_d3d11_checkpoint.c",
        "$source/src/neptune/npt_creation.c",
        "$source/src/mesa/util/hash_table.c", "$source/src/mesa/util/ralloc.c",
        "$source/src/mesa/util/u_debug.c", '-pthread', '-Wl,--gc-sections',
        '-Wl,-z,max-page-size=16384', '-ldl', '-llog', '-o', $target)
    & $clang @arguments
    if ($LASTEXITCODE) { throw 'D3D11 checkpoint test compile failed' }
    if ($CompileOnly) { Write-Host 'PASS: ARM64 checkpoint continuation probe compiled; device tests not run'; return }
    $devices = & $adb @adbArguments devices
    if ($LASTEXITCODE -or -not ($devices | Where-Object { $_ -match ('^' + [regex]::Escape($Serial) + '\s+device$') })) {
        throw 'Android device is not connected; no test or deployment has run'
    }
    $vmStatus = & python "$root/scripts/vm_cli.py" --port $Port --serial $Serial --package $Package status
    if ($LASTEXITCODE) { throw 'Cannot verify VM state; device GPU tests have not started' }
    $vmState = ($vmStatus -join "`n") | ConvertFrom-Json
    if ($vmState.running) {
        throw 'VM is running; leave it intact and run GPU checkpoint tests after it has safely stopped'
    }
    # Separate process/directory; avoid competing with a live VM for GPU/RAM.
    $remote = '/data/local/tmp/windowsios-d3d11-checkpoint-20261128'
    & $adb @adbArguments -s $Serial shell "mkdir -p $remote"
    if ($LASTEXITCODE) { throw 'Create isolated test directory failed' }
    & $adb @adbArguments -s $Serial push $target "$remote/test"
    if ($LASTEXITCODE) { throw 'Push executable failed' }
    foreach ($name in @('libd3d11.so', 'libdxgi.so', 'libvkd3d-proton-d3d12.so',
        'libvkd3d-proton-d3d12core.so', 'libvulkan_turnip.so', 'libadrenotools.so',
        'libhook_impl.so', 'libmain_hook.so')) {
        $library = Join-Path $root ".cache/android/gpu-install/lib/$name"
        Write-Host "$name SHA256=$((Get-FileHash -LiteralPath $library).Hash)"
        & $adb @adbArguments -s $Serial push $library "$remote/$name"
        if ($LASTEXITCODE) { throw "Push $name failed" }
    }
    & $adb @adbArguments -s $Serial push "$root/build/android/native/libwindowsvulkan.so" "$remote/libwindowsvulkan.so"
    if ($LASTEXITCODE) { throw 'Push Vulkan loader failed' }
    & $adb @adbArguments -s $Serial shell "cd $remote && chmod 700 test && export LD_LIBRARY_PATH=$remote && export TMPDIR=$remote && export XDG_CACHE_HOME=$remote/cache && export DXVK_WSI_DRIVER=Headless && ./test export $remote/archive && ./test import $remote/archive"
    if ($LASTEXITCODE) { throw "Actual D3D11 cross-process checkpoint failed: $LASTEXITCODE" }
    Write-Host 'PASS: D3D11 resources and pipeline restored; next Draw verified in a new process'
} finally {
    Stop-Transcript | Out-Null
}
