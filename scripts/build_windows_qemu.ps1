param(
    [string]$SourceRoot,
    [string]$MingwRoot = 'C:\mingw64',
    [string]$Python = 'C:\Python313\python.exe',
    [int]$Jobs = 6
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
if (!$SourceRoot) { $SourceRoot = Join-Path $projectRoot '.cache\desktop\qemu-source' }
$buildRoot = Join-Path $projectRoot 'build\desktop\qemu-neptune'
$temporaryRoot = Join-Path $projectRoot '.cache\desktop\tmp'
New-Item -ItemType Directory -Force -Path $temporaryRoot, $buildRoot | Out-Null
$env:TEMP = $env:TMP = $temporaryRoot

if (!(Test-Path -LiteralPath (Join-Path $SourceRoot 'configure'))) {
    $upstream = Join-Path $projectRoot '.cache\android\downloads\utm-qemu'
    & git -C $upstream worktree add --detach $SourceRoot 8ab298bc52158e52bbaf91b7f91b75d46d7384c9
    if ($LASTEXITCODE) { throw 'Cannot create isolated UTM QEMU checkout.' }
    & git -C $SourceRoot sparse-checkout disable
    if ($LASTEXITCODE) { throw 'Cannot populate the QEMU checkout.' }
}
$SourceRoot = (Resolve-Path -LiteralPath $SourceRoot).Path
$revision = & git -C $SourceRoot rev-parse HEAD
if ($LASTEXITCODE -or $revision -ne '8ab298bc52158e52bbaf91b7f91b75d46d7384c9') {
    throw 'This adapter requires the pinned UTM QEMU source revision.'
}
$patchPath = Join-Path $projectRoot 'patches\qemu-windows-native-build.patch'
& git -C $SourceRoot apply --reverse --check $patchPath 2>$null
if ($LASTEXITCODE) {
    & git -C $SourceRoot apply --check $patchPath
    if ($LASTEXITCODE) { throw 'QEMU Windows patch conflicts with local edits.' }
    & git -C $SourceRoot apply $patchPath
    if ($LASTEXITCODE) { throw 'Cannot apply QEMU Windows compatibility fixes.' }
}
$dependencyPrefix = Join-Path $projectRoot '.cache\desktop\qemu-dependencies\sysroot\mingw64'
if (!(Test-Path -LiteralPath (Join-Path $dependencyPrefix 'lib\pkgconfig\glib-2.0.pc'))) {
    & $Python (Join-Path $PSScriptRoot 'prepare_windows_qemu_deps.py')
    if ($LASTEXITCODE) { throw 'Cannot prepare isolated QEMU dependencies.' }
}
$env:PATH = "$dependencyPrefix\bin;$MingwRoot\bin;$(Split-Path $Python);C:\Program Files\Git\usr\bin;" + $env:PATH
$env:PKG_CONFIG_LIBDIR = "$dependencyPrefix/lib/pkgconfig"
# Pass paths through the environment, without interpolating shell source.
$env:WINDOWSIOS_QEMU_BUILD = $buildRoot.Replace('\', '/')
$env:WINDOWSIOS_QEMU_SOURCE = $SourceRoot.Replace('\', '/')
$env:WINDOWSIOS_QEMU_PYTHON = $Python.Replace('\', '/')
$env:WINDOWSIOS_QEMU_CC = "$MingwRoot/bin/gcc.exe".Replace('\', '/')
$env:WINDOWSIOS_QEMU_CXX = "$MingwRoot/bin/g++.exe".Replace('\', '/')
$bash = 'C:\Program Files\Git\bin\bash.exe'
& $bash -c 'cd "$WINDOWSIOS_QEMU_BUILD" && bash "$WINDOWSIOS_QEMU_SOURCE/configure" --target-list=aarch64-softmmu --python="$WINDOWSIOS_QEMU_PYTHON" --cc="$WINDOWSIOS_QEMU_CC" --cxx="$WINDOWSIOS_QEMU_CXX" --disable-docs --disable-gtk --disable-sdl --disable-werror --disable-tools --disable-guest-agent --disable-guest-agent-msi'
if ($LASTEXITCODE) { throw 'Windows QEMU configure failed.' }
# The UTM configure defaults can override --disable-werror in its cross file.
& (Join-Path $buildRoot 'pyvenv\Scripts\meson.exe') configure $buildRoot -Dwerror=false
if ($LASTEXITCODE) { throw 'Cannot configure native compiler warning policy.' }
& (Join-Path $MingwRoot 'bin\ninja.exe') -C $buildRoot qemu-system-aarch64.exe "-j$Jobs"
if ($LASTEXITCODE) { throw 'Windows QEMU build failed.' }

$binary = Join-Path $buildRoot 'qemu-system-aarch64.exe'
@{
    sourceRevision = $revision
    compatibilityPatchSha256 = (Get-FileHash -LiteralPath $patchPath -Algorithm SHA256).Hash
    dependencyLockSha256 = (Get-FileHash -LiteralPath (Join-Path $projectRoot '.cache\desktop\qemu-dependencies\packages.lock.json') -Algorithm SHA256).Hash
    binarySha256 = (Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash
    validation = 'Build only; guest rendering and distribution validation are separate.'
} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $buildRoot 'provenance.json') -Encoding utf8
Write-Host "Windows QEMU built: $binary"
