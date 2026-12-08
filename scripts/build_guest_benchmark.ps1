param(
    [ValidateSet('arm64', 'x64')]
    [string]$Architecture = 'arm64',
    [string]$OutputDirectory = (Join-Path (Split-Path $PSScriptRoot -Parent) 'build\android\guest-bench')
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$msvc = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.50.35717'
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$version = '10.0.26100.0'
$compiler = Join-Path $msvc "bin\Hostx64\$Architecture\cl.exe"
$linker = Join-Path $msvc "bin\Hostx64\$Architecture\link.exe"
foreach ($tool in @($compiler, $linker)) {
    if (-not (Test-Path -LiteralPath $tool)) { throw "Missing compiler: $tool" }
}
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$object = Join-Path $OutputDirectory "winanvm-bench-$Architecture.obj"
$binary = Join-Path $OutputDirectory "winanvm-bench-$Architecture.exe"
$savedInclude, $savedLib = $env:INCLUDE, $env:LIB
try {
    $env:INCLUDE = @(
        "$msvc\include", "$sdk\Include\$version\ucrt",
        "$sdk\Include\$version\um", "$sdk\Include\$version\shared"
    ) -join ';'
    $env:LIB = @(
        "$msvc\lib\$Architecture", "$sdk\Lib\$version\ucrt\$Architecture",
        "$sdk\Lib\$version\um\$Architecture"
    ) -join ';'
    & $compiler /nologo /TC /std:c11 /W4 /WX /O2 /MT /fp:precise `
        /DUNICODE /D_UNICODE /c (Join-Path $root 'tools\guest-bench\winanvm-bench.c') "/Fo$object"
    if ($LASTEXITCODE) { throw "Benchmark compilation failed: $LASTEXITCODE" }
    & $linker /nologo "/OUT:$binary" $object kernel32.lib user32.lib shell32.lib ole32.lib dwmapi.lib
    if ($LASTEXITCODE) { throw "Benchmark linking failed: $LASTEXITCODE" }
} finally {
    $env:INCLUDE, $env:LIB = $savedInclude, $savedLib
}
Copy-Item -LiteralPath (Join-Path $root 'scripts\run_guest_benchmarks.ps1') -Destination $OutputDirectory
Write-Host "Benchmark: $binary"
Write-Host "SHA256: $((Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash)"
