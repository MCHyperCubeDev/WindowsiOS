param(
    [string]$SourceDirectory = '',
    [string]$ToolchainDirectory = '',
    [string]$MakeExecutable = 'C:\mingw64\bin\mingw32-make.exe',
    [ValidateRange(1, 64)][int]$Jobs = 6
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $SourceDirectory) {
    $SourceDirectory = Join-Path $root '.cache\android\driver-build\virtio-d3d11'
}
if (-not $ToolchainDirectory) {
    $ToolchainDirectory = Join-Path $root '.cache\android\toolchains\llvm-mingw-20261117\bin'
}
$source = (Resolve-Path -LiteralPath $SourceDirectory).Path
$toolchain = (Resolve-Path -LiteralPath $ToolchainDirectory).Path
$patches = @(
    (Join-Path $root 'patches\droidvm-dxgi-gpu-blit.patch'),
    (Join-Path $root 'patches\droidvm-full-precision-diagnostic.patch'),
    (Join-Path $root 'patches\droidvm-minf10-signature.patch'),
    (Join-Path $root 'patches\droidvm-resource-convert.patch')
)
foreach ($required in @(
    $MakeExecutable,
    $patches[0],
    $patches[1],
    $patches[2],
    $patches[3],
    (Join-Path $toolchain 'aarch64-w64-mingw32-g++.exe'),
    (Join-Path $source 'Makefile'),
    (Join-Path $source 'thirdparty\dxvk\src\d3d11\d3d11_device.cpp'),
    (Join-Path $source 'thirdparty\triton\src\virtio\neptune\triton\tritonBlitShaders.h')
)) {
    if (-not (Test-Path -LiteralPath $required)) { throw "Missing build input: $required" }
}

$savedPath = $env:PATH
Push-Location $source
try {
    $env:PATH = "$toolchain;C:\Program Files\Git\usr\bin;$savedPath"
    foreach ($patch in $patches) {
        & git apply --ignore-space-change --reverse --check $patch 2>$null
        if ($LASTEXITCODE) {
            & git apply --ignore-space-change --check $patch
            if ($LASTEXITCODE) { throw "Patch does not match this prepared UMD source tree: $patch" }
            & git apply --ignore-space-change $patch
            if ($LASTEXITCODE) { throw "Failed to apply patch: $patch" }
        }
    }
    & $MakeExecutable BUILD_DIR=build-arm64 PREFIX=aarch64-w64-mingw32 "-j$Jobs"
    if ($LASTEXITCODE) { throw "D3D11 UMD build failed: $LASTEXITCODE" }
    $binary = Join-Path $source 'build-arm64\dist\dx11um_virtio.dll'
    $bytes = [IO.File]::ReadAllBytes($binary)
    if ($bytes.Length -lt 64 -or [BitConverter]::ToUInt16($bytes, 0) -ne 0x5a4d) {
        throw 'The D3D11 UMD is not a PE image.'
    }
    $peOffset = [BitConverter]::ToInt32($bytes, 0x3c)
    if ($peOffset -lt 0 -or $peOffset -gt $bytes.Length - 6 -or
        [BitConverter]::ToUInt32($bytes, $peOffset) -ne 0x4550 -or
        [BitConverter]::ToUInt16($bytes, $peOffset + 4) -ne 0xaa64) {
        throw 'The D3D11 UMD is not an ARM64 PE image.'
    }
    $versionHeader = Join-Path $source 'build-arm64\version.h'
    $expectedVersion = [regex]::Match([IO.File]::ReadAllText($versionHeader),
        '(?m)^#define[ \t]+DXVK_VERSION[ \t]+"(umd-[0-9a-f]{64})"[ \t]*\r?$')
    if (-not $expectedVersion.Success) {
        throw 'DXVK version.h is missing the shader-cache content fingerprint.'
    }
    $cacheVersion = $expectedVersion.Groups[1].Value
    $embeddedVersions = @([regex]::Matches([Text.Encoding]::ASCII.GetString($bytes),
        'umd-[0-9a-f]{64}(?=\x00)') | ForEach-Object Value | Sort-Object -Unique)
    if ($embeddedVersions.Count -ne 1 -or $embeddedVersions[0] -cne $cacheVersion) {
        throw "D3D11 UMD does not embed the expected DXVK shader-cache fingerprint: $cacheVersion"
    }
    Write-Host "UMD: $binary"
    Write-Host "DXVK shader-cache version: $cacheVersion"
    Write-Host "SHA256: $((Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash)"
} finally {
    Pop-Location
    $env:PATH = $savedPath
}
