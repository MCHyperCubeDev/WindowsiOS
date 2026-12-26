param([string]$MingwRoot='C:\mingw64')
$ErrorActionPreference='Stop'
$projectRoot=Split-Path $PSScriptRoot -Parent
$buildRoot=Join-Path $projectRoot 'build\desktop\direct-jit'
$env:TEMP=$env:TMP=Join-Path $projectRoot '.cache\desktop\tmp'
New-Item -ItemType Directory -Force -Path $buildRoot,$env:TEMP | Out-Null
& "$MingwRoot/bin/cmake.exe" -S "$projectRoot/desktop/direct-jit" -B $buildRoot -G Ninja `
    "-DCMAKE_C_COMPILER=$MingwRoot/bin/gcc.exe" "-DCMAKE_MAKE_PROGRAM=$MingwRoot/bin/ninja.exe"
if($LASTEXITCODE){throw 'Direct x64 JIT configure failed.'}
& "$MingwRoot/bin/cmake.exe" --build $buildRoot -j 4
if($LASTEXITCODE){throw 'Direct x64 JIT build failed.'}
& "$buildRoot/windowsios_direct_jit_test.exe" 2>&1 | Tee-Object -FilePath "$buildRoot/verification.log"
if($LASTEXITCODE){throw 'Direct x64 JIT verification failed.'}
if(Test-Path -LiteralPath "$buildRoot/windowsios_direct_differential_test.exe") {
    & "$buildRoot/windowsios_direct_differential_test.exe" 2>&1 |
        Tee-Object -FilePath "$buildRoot/differential.log"
    if($LASTEXITCODE){throw 'Direct x64 JIT differential verification failed.'}
}
