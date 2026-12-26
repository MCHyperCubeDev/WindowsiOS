param([string]$NdkRoot)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$cache = Join-Path $projectRoot '.cache/android'
$downloads = Join-Path $cache 'downloads'
$prefix = Join-Path $cache 'gpu-install/lib'
$build = Join-Path $cache 'gpu-build/adrenotools'
$source = Join-Path $downloads 'libadrenotools'
$revision = '8fae8ce254dfc1344527e05301e43f37dea2df80'
if (-not $NdkRoot) {
    $NdkRoot = Join-Path $downloads 'android-ndk-r30-windows/android-ndk-r30'
}
$env:TEMP = Join-Path $cache 'tmp'
$env:TMP = $env:TEMP
New-Item -ItemType Directory -Force -Path $downloads, $prefix, $env:TEMP | Out-Null

function Invoke-Checked {
    param([string]$Program, [string[]]$Arguments)
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit code $LASTEXITCODE" }
}

if (-not (Test-Path -LiteralPath $source)) {
    Invoke-Checked git @('init', $source)
    Invoke-Checked git @('-C', $source, 'remote', 'add', 'origin', 'https://github.com/bylaws/libadrenotools.git')
    Invoke-Checked git @('-C', $source, 'fetch', '--depth', '1', 'origin', $revision)
    Invoke-Checked git @('-C', $source, 'checkout', '--detach', 'FETCH_HEAD')
}
$actualRevision = & git -C $source rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $actualRevision -ne $revision) {
    throw "AdrenoTools must use revision $revision in $source."
}
Invoke-Checked git @('-C', $source, 'submodule', 'update', '--init', '--recursive', '--depth', '1')
$cmake = (Get-Command cmake.exe -ErrorAction Stop).Source
$ninja = (Get-Command ninja.exe -ErrorAction Stop).Source
Invoke-Checked $cmake @(
    '-S', $source, '-B', $build, '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja",
    "-DCMAKE_TOOLCHAIN_FILE=$NdkRoot/build/cmake/android.toolchain.cmake",
    '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-28', '-DANDROID_STL=c++_static',
    '-DCMAKE_BUILD_TYPE=Release', '-DBUILD_SHARED_LIBS=ON',
    '-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-z,max-page-size=16384'
)
Invoke-Checked $cmake @('--build', $build, '--parallel', '4')
foreach ($library in @('libadrenotools.so', 'src/hook/libhook_impl.so', 'src/hook/libmain_hook.so')) {
    Copy-Item -LiteralPath (Join-Path $build $library) -Destination $prefix -Force
}
$archive = Join-Path $downloads 'Turnip_v26.0.0_R8.zip'
if (-not (Test-Path -LiteralPath $archive)) {
    Invoke-WebRequest 'https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/Turnip_v26.0.0_R8.zip' -OutFile $archive
}
$expectedHash = 'E634DB0F929E2205E95511C769071817D0390180EC72C8E690BC76375E813715'
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $expectedHash) {
    throw "Turnip archive SHA256 mismatch: $archive"
}
$driver = Join-Path $downloads 'turnip-26-r8'
Expand-Archive -LiteralPath $archive -DestinationPath $driver -Force
Copy-Item -LiteralPath (Join-Path $driver 'vulkan.ad07xx.so') -Destination (Join-Path $prefix 'libvulkan_turnip.so') -Force
$notices = Join-Path $projectRoot 'android/app/src/main/assets/gpu'
New-Item -ItemType Directory -Force -Path $notices | Out-Null
Copy-Item -LiteralPath (Join-Path $source 'LICENSE') -Destination (Join-Path $notices 'AdrenoTools-LICENSE.txt') -Force
Copy-Item -LiteralPath (Join-Path $source 'lib/linkernsbypass/LICENSE') -Destination (Join-Path $notices 'linkernsbypass-LICENSE.txt') -Force
Copy-Item -LiteralPath (Join-Path $downloads 'dxvk-native/LICENSE') -Destination (Join-Path $notices 'DXVK-LICENSE.txt') -Force
Copy-Item -LiteralPath (Join-Path $downloads 'dxvk-native/subprojects/directx-native/LICENSE') -Destination (Join-Path $notices 'directx-native-LICENSE.txt') -Force
$mesaLicenses = Join-Path $downloads 'mesa26-licenses'
New-Item -ItemType Directory -Force -Path $mesaLicenses | Out-Null
foreach ($license in @('Apache-2.0', 'BSL-1.0', 'GPL-1.0-or-later', 'GPL-2.0-only', 'MIT', 'SGI-B-2.0')) {
    $licenseFile = Join-Path $mesaLicenses "$license.txt"
    if (-not (Test-Path -LiteralPath $licenseFile)) {
        Invoke-WebRequest "https://raw.githubusercontent.com/chaotic-cx/mesa-mirror/e9a83d530cce/licenses/$license" -OutFile $licenseFile
    }
    Copy-Item -LiteralPath $licenseFile -Destination (Join-Path $notices "Mesa-$license.txt") -Force
}
Write-Host "Turnip and AdrenoTools installed in $prefix"
