param(
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [string]$MingwRoot = 'C:\mingw64',
    [string]$QemuRoot = 'C:\Program Files\qemu',
    [switch]$BundleQemu,
    [switch]$SkipDownload
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$cacheRoot = Join-Path $projectRoot '.cache\desktop'
$buildRoot = Join-Path $projectRoot 'build\desktop'
$temporaryRoot = Join-Path $cacheRoot 'tmp'
New-Item -ItemType Directory -Force -Path $temporaryRoot | Out-Null
$env:TEMP = $temporaryRoot
$env:TMP = $temporaryRoot
$env:NUGET_PACKAGES = Join-Path $cacheRoot 'nuget'
$platform = if ($env:PROCESSOR_ARCHITECTURE -eq 'AMD64') { 'x64' } else { $env:PROCESSOR_ARCHITECTURE }
if ($platform -ne 'x64') { throw 'This desktop target currently requires a Windows x64 host.' }
$desktopProject = Join-Path $projectRoot 'desktop\WindowsiOS.Desktop\WindowsiOS.Desktop.csproj'

# Use the installed runtime by default. Provision a portable copy only on request.
$installedQemu = Join-Path $QemuRoot 'qemu-system-aarch64.exe'
if (!$BundleQemu) {
    if (!(Test-Path -LiteralPath $installedQemu)) {
        throw "Missing $installedQemu. Install QEMU, pass -QemuRoot, or use -BundleQemu."
    }
    & $installedQemu --version
    if ($LASTEXITCODE) { throw 'Installed QEMU could not start.' }
}
if ($BundleQemu) {
# Pin both the upstream Windows package and its published digest.
$qemuDate = '20260811'
$qemuName = "qemu-w64-setup-$qemuDate.exe"
$qemuHash = '5bcf9eed634e8575a37b74f445af41a2fe4106da512d0c30c368301d4c105037fdfab40a5287367a28a957624cddebbc8c07e16c88ab6634f554cdf3d16bf543'
$downloads = Join-Path $cacheRoot 'qemu-downloads'
$archive = Join-Path $downloads $qemuName
$qemuRoot = Join-Path $cacheRoot "qemu-$qemuDate"
New-Item -ItemType Directory -Force -Path $downloads | Out-Null
if (!(Test-Path -LiteralPath $archive)) {
    if ($SkipDownload) { throw "Missing $archive" }
    & curl.exe --fail --location --retry 2 --output $archive "https://qemu.weilnetz.de/w64/$qemuName"
    if ($LASTEXITCODE) { throw 'QEMU download failed.' }
}
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA512).Hash -ine $qemuHash) {
    throw 'The QEMU archive does not match the pinned SHA512.'
}
if (!(Test-Path -LiteralPath (Join-Path $qemuRoot 'qemu-system-aarch64.exe'))) {
    & 7z.exe x $archive "-o$qemuRoot" -y -bso0 -bsp0
    if ($LASTEXITCODE) { throw 'QEMU extraction failed. Install 7-Zip or extract the checked archive with 7z.' }
}
$runtime = Join-Path $buildRoot 'qemu-bundle\qemu'
$firmwareDirectory = Join-Path $buildRoot 'qemu-bundle\firmware'
New-Item -ItemType Directory -Force -Path $runtime, $firmwareDirectory | Out-Null
foreach ($file in Get-ChildItem -LiteralPath $qemuRoot -File) {
    if ($file.Extension -eq '.dll' -or $file.Name -in @('qemu-system-aarch64.exe', 'qemu-img.exe', 'COPYING', 'COPYING.LIB')) {
        Copy-Item -LiteralPath $file.FullName -Destination $runtime -Force
    }
}
foreach ($directory in @('share', 'lib')) {
    $bundleDirectory = Join-Path $runtime $directory
    New-Item -ItemType Directory -Force -Path $bundleDirectory | Out-Null
    & robocopy.exe (Join-Path $qemuRoot $directory) $bundleDirectory /E /R:1 /W:1 /NFL /NDL /NJH /NJS /NP
    if ($LASTEXITCODE -ge 8) { throw "Could not copy QEMU $directory data." }
}
Copy-Item -LiteralPath (Join-Path $projectRoot 'android\app\src\main\assets\firmware\QEMU_EFI.fd') -Destination $firmwareDirectory -Force
Copy-Item -LiteralPath (Join-Path $projectRoot 'android\app\src\main\assets\firmware\copyright.txt') -Destination $firmwareDirectory -Force
@{
    archive = $qemuName; sha512 = $qemuHash
    source = 'https://qemu.weilnetz.de/w64/'; qemuSource = 'https://gitlab.com/qemu-project/qemu'
    version = (& (Join-Path $runtime 'qemu-system-aarch64.exe') --version | Select-Object -First 1)
} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $runtime 'provenance.json') -Encoding utf8
}

dotnet restore $desktopProject -p:Platform=$platform
if ($LASTEXITCODE) { throw 'WinUI restore failed.' }
$winuiHeader = Get-ChildItem -LiteralPath (Join-Path $env:NUGET_PACKAGES 'microsoft.windowsappsdk.winui') -Recurse -Filter 'microsoft.ui.xaml.media.dxinterop.h' |
    Sort-Object FullName -Descending | Select-Object -First 1
if (!$winuiHeader) { throw 'WinUI SDK interop header was not restored.' }
$cmake = Join-Path $MingwRoot 'bin\cmake.exe'
$native = Join-Path $buildRoot 'presenter'
& $cmake -S (Join-Path $projectRoot 'desktop\native') -B $native -G Ninja `
    "-DCMAKE_C_COMPILER=$MingwRoot/bin/gcc.exe" "-DCMAKE_CXX_COMPILER=$MingwRoot/bin/g++.exe" `
    "-DCMAKE_MAKE_PROGRAM=$MingwRoot/bin/ninja.exe" "-DWINUI_SDK_INCLUDE=$($winuiHeader.DirectoryName)" `
    -DBUILD_LEGACY_JIT=OFF -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE) { throw 'Presenter CMake configuration failed.' }
& $cmake --build $native --target windowsios_present windowsios_frame_clock_test windowsios_present_test -j 8
if ($LASTEXITCODE) { throw 'Presenter build failed.' }
New-Item -ItemType Directory -Force -Path (Join-Path $buildRoot 'native') | Out-Null
Copy-Item -LiteralPath (Join-Path $native 'windowsios_present.dll') -Destination (Join-Path $buildRoot 'native') -Force
& (Join-Path $native 'windowsios_frame_clock_test.exe')
if ($LASTEXITCODE) { throw 'Presenter frame clock check failed.' }
dotnet build $desktopProject -c $Configuration -p:Platform=$platform "-p:MingwRoot=$MingwRoot" "-p:IncludeBundledQemu=$($BundleQemu.IsPresent)" --no-restore -v:minimal
if ($LASTEXITCODE) { throw 'WinUI build failed.' }
Write-Host 'Desktop build complete. The app launches full QEMU; the legacy Unicorn adapter is not used.'
