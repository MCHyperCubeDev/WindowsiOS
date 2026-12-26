param(
    [string]$SourceRoot,
    [string]$MingwRoot = 'C:\mingw64'
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
if (!$SourceRoot) { $SourceRoot = Join-Path $projectRoot '.cache\android\downloads\utm-virglrenderer' }
$SourceRoot = (Resolve-Path -LiteralPath $SourceRoot).Path
$buildRoot = Join-Path $projectRoot 'build\desktop\neptune-native'
$temporaryRoot = Join-Path $projectRoot '.cache\desktop\tmp'
New-Item -ItemType Directory -Force -Path $temporaryRoot, $buildRoot | Out-Null
$env:TEMP = $env:TMP = $temporaryRoot
$cmake = Join-Path $MingwRoot 'bin\cmake.exe'
& $cmake -S (Join-Path $projectRoot 'desktop\neptune') -B $buildRoot -G Ninja `
    "-DCMAKE_C_COMPILER=$MingwRoot/bin/gcc.exe" "-DCMAKE_MAKE_PROGRAM=$MingwRoot/bin/ninja.exe" `
    "-DNEPTUNE_SOURCE_ROOT=$SourceRoot"
if ($LASTEXITCODE) { throw 'Native Neptune configure failed.' }
& $cmake --build $buildRoot --target windowsios_neptune_test -j 4
if ($LASTEXITCODE) { throw 'Native Neptune build failed.' }
foreach ($dependency in @('libwinpthread-1.dll', 'libgcc_s_seh-1.dll')) {
    Copy-Item -LiteralPath (Join-Path $MingwRoot "bin\$dependency") -Destination $buildRoot -Force
}
& (Join-Path $buildRoot 'windowsios_neptune_test.exe') 2>&1 |
    Tee-Object -FilePath (Join-Path $buildRoot 'verification.log')
if ($LASTEXITCODE) { throw 'Native Neptune renderer verification failed.' }

$revision = & git -C $SourceRoot rev-parse HEAD
if ($LASTEXITCODE) { throw 'Cannot identify renderer source revision.' }
$inputs = @(
    Get-ChildItem -LiteralPath (Join-Path $buildRoot 'neptune') -File
    Get-ChildItem -LiteralPath (Join-Path $SourceRoot 'src\neptune\neptune-protocol') -File
    Get-ChildItem -LiteralPath (Join-Path $SourceRoot 'src') -File
    Get-ChildItem -LiteralPath (Join-Path $SourceRoot 'src\mesa') -Recurse -File
    Get-ChildItem -LiteralPath (Join-Path $SourceRoot 'src\gallium') -Recurse -File
    Get-ChildItem -LiteralPath (Join-Path $SourceRoot 'subprojects\directx-native\include') -Recurse -File
    Get-ChildItem -LiteralPath (Join-Path $projectRoot 'desktop\neptune') -File
    Get-Item -LiteralPath (Join-Path $projectRoot 'desktop\tests\native\test_neptune_renderer.c')
)
$hashes = foreach ($file in ($inputs | Sort-Object FullName -Unique)) {
    @{ path = $file.FullName; sha256 = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash }
}
@{
    sourceRevision = $revision
    stagedSourceSha256 = $hashes
    dllSha256 = (Get-FileHash -LiteralPath (Join-Path $buildRoot 'windowsios_neptune.dll') -Algorithm SHA256).Hash
    validation = 'Native decoder, GPU pixels, shared texture, NT handles, GPU fences and cleanup; QEMU guest integration pending.'
} | ConvertTo-Json -Depth 5 |
    Set-Content -LiteralPath (Join-Path $buildRoot 'provenance.json') -Encoding utf8
Write-Host "Native Neptune backend verified: $buildRoot\windowsios_neptune.dll"
