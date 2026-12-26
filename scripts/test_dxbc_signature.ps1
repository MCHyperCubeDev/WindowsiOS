param([ValidateSet('DroidVM', 'Neptune')][string]$Target = 'DroidVM')

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$sourceTree = if ($Target -eq 'Neptune') { '.cache\android\downloads\dxvk-native' } else {
    '.cache\android\driver-build\virtio-d3d11\thirdparty\dxvk'
}
$source = Join-Path (Join-Path $root $sourceTree) 'subprojects\dxbc-spirv'
$compiler = Join-Path $root '.cache\android\toolchains\llvm-mingw-20261117\bin\x86_64-w64-mingw32-g++.exe'
$output = Join-Path $root "build\android\test-dxbc-signature-$Target.exe"
$sources = @(
    'dxbc\dxbc_signature.cpp',
    'dxbc\dxbc_types.cpp',
    'dxbc\dxbc_container.cpp',
    'dxbc\dxbc_parser.cpp',
    'ir\ir.cpp',
    'util\util_log.cpp',
    'util\util_swizzle.cpp',
    'util\util_md5.cpp'
) | ForEach-Object { Join-Path $source $_ }
New-Item -ItemType Directory -Force -Path (Split-Path $output -Parent) | Out-Null
& $compiler -std=c++17 -include new -O2 -ffunction-sections -fdata-sections -static '-Wl,--gc-sections' `
    "-I$source" (Join-Path $root 'tests\test_dxbc_signature.cpp') @sources -o $output
if ($LASTEXITCODE) { throw "Signature test build failed: $LASTEXITCODE" }
& $output
if ($LASTEXITCODE) { throw "Signature normalization test failed: $LASTEXITCODE" }
