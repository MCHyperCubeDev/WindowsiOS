param(
    [switch]$AndroidDevice,
    [string]$Serial = 'adb-385885c-Q574D4._adb-tls-connect._tcp',
    [string]$Package = 'com.antutu.ABenchMark',
    [ValidateRange(1, 65535)]
    [int]$Port = 5037
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$out = Join-Path $root 'build/android/neptune-d3d11-checkpoint'
$native = Join-Path $root 'build/desktop/neptune-native'
$source = Join-Path $root '.cache/android/downloads/utm-virglrenderer'
$mingw = 'C:/mingw64/bin'
$env:TEMP = Join-Path $root '.cache/android/tmp'
$env:TMP = $env:TEMP
New-Item -ItemType Directory -Force -Path $out, $native, $env:TEMP | Out-Null
Start-Transcript -Path (Join-Path $out 'validation.log') -Force | Out-Null
try {
    & "$PSScriptRoot/run_android_neptune_d3d11_checkpoint.ps1" -CompileOnly
    & "$mingw/gcc.exe" -std=c11 -Wall -Wextra -Werror "-I$source/src/neptune" "-I$out" `
        "$root/tests/test_neptune_pipeline_archive.c" "$source/src/neptune/npt_creation.c" `
        -o "$out/test_pipeline_archive.exe"
    if ($LASTEXITCODE) { throw 'Portable archive test compile failed' }
    & "$out/test_pipeline_archive.exe" 2>&1 | Tee-Object -FilePath "$out/archive-validation.log"
    if ($LASTEXITCODE) { throw 'Portable archive validation failed' }
    & "$mingw/cmake.exe" -S "$root/desktop/neptune" -B $native -G Ninja `
        "-DCMAKE_C_COMPILER=$mingw/gcc.exe" "-DCMAKE_MAKE_PROGRAM=$mingw/ninja.exe" `
        "-DNEPTUNE_SOURCE_ROOT=$source"
    if ($LASTEXITCODE) { throw 'Native checkpoint configure failed' }
    & "$mingw/cmake.exe" --build $native --target windowsios_checkpoint_test windowsios_checkpoint_wire_test -j 4
    if ($LASTEXITCODE) { throw 'Native checkpoint build failed' }
    foreach ($dependency in @('libwinpthread-1.dll', 'libgcc_s_seh-1.dll')) {
        Copy-Item -LiteralPath "$mingw/$dependency" -Destination $native -Force
    }
    & "$native/windowsios_checkpoint_test.exe" export "$native/checkpoint-pipeline" 2>&1 |
        Tee-Object -FilePath "$out/windows-export.log"
    if ($LASTEXITCODE) { throw 'Native GPU checkpoint export failed' }
    & "$native/windowsios_checkpoint_test.exe" import "$native/checkpoint-pipeline" 2>&1 |
        Tee-Object -FilePath "$out/windows-import.log"
    if ($LASTEXITCODE) { throw 'Native GPU checkpoint import/continued Draw failed' }
    & "$native/windowsios_checkpoint_wire_test.exe" export "$native/checkpoint-wire.bin" 2>&1 |
        Tee-Object -FilePath "$out/windows-wire-export.log"
    if ($LASTEXITCODE) { throw 'Production protocol checkpoint export failed' }
    & "$native/windowsios_checkpoint_wire_test.exe" import "$native/checkpoint-wire.bin" 2>&1 |
        Tee-Object -FilePath "$out/windows-wire-import.log"
    if ($LASTEXITCODE) { throw 'Production protocol checkpoint continuation failed' }
    if ($AndroidDevice) {
        & "$PSScriptRoot/run_android_neptune_d3d11_checkpoint.ps1" -Serial $Serial -Package $Package -Port $Port
    } else {
        Write-Host 'Android device execution not run; use -AndroidDevice when ADB is connected.'
    }
} finally {
    Stop-Transcript | Out-Null
}
