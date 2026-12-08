param([string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $root 'build\android\guest-video' }
$msvc = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.50.35717'
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$version = '10.0.26100.0'
$compiler = Join-Path $msvc 'bin\Hostx64\arm64\cl.exe'
$linker = Join-Path $msvc 'bin\Hostx64\arm64\link.exe'
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$object = Join-Path $OutputDirectory 'video-capabilities-arm64.obj'
$binary = Join-Path $OutputDirectory 'video-capabilities-arm64.exe'
$savedInclude, $savedLib = $env:INCLUDE, $env:LIB
try {
    $env:INCLUDE = "$msvc\include;$sdk\Include\$version\ucrt;$sdk\Include\$version\um;$sdk\Include\$version\shared"
    $env:LIB = "$msvc\lib\arm64;$sdk\Lib\$version\ucrt\arm64;$sdk\Lib\$version\um\arm64"
    & $compiler /nologo /std:c++17 /EHsc /W4 /WX /O2 /MT /c `
        (Join-Path $root 'tools\guest-video\video-capabilities.cpp') "/Fo$object"
    if ($LASTEXITCODE) { throw "Video capability probe compile failed: $LASTEXITCODE" }
    & $linker /nologo "/OUT:$binary" $object kernel32.lib d3d11.lib dxgi.lib dxguid.lib
    if ($LASTEXITCODE) { throw "Video capability probe link failed: $LASTEXITCODE" }
} finally {
    $env:INCLUDE, $env:LIB = $savedInclude, $savedLib
}
Write-Host "Read-only ARM64 video capability probe: $binary"
