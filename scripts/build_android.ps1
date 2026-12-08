param(
    [string]$SdkRoot,
    [string]$NdkRoot,
    [switch]$CheckOnly
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$cacheRoot = Join-Path $projectRoot '.cache\android'
if (-not $SdkRoot) { $SdkRoot = Join-Path $cacheRoot 'sdk' }
$ndkArchivePattern = 'android-ndk-r27c-windows*.zip'
$defaultNdkRoot = Join-Path $cacheRoot 'sdk\ndk\27.2.12479018'
$downloadedR30 = Join-Path $cacheRoot 'downloads\android-ndk-r30-windows\android-ndk-r30'
if ((Get-ChildItem -LiteralPath (Join-Path $cacheRoot 'downloads') -Filter 'android-ndk-r30-windows*.zip' -File -ErrorAction SilentlyContinue) -or
    (Test-Path -LiteralPath (Join-Path $cacheRoot 'sdk\ndk\r30\build\cmake\android.toolchain.cmake')) -or
    (Test-Path -LiteralPath (Join-Path $downloadedR30 'build\cmake\android.toolchain.cmake'))) {
    $ndkArchivePattern = 'android-ndk-r30-windows*.zip'
    $defaultNdkRoot = if (Test-Path -LiteralPath (Join-Path $downloadedR30 'build\cmake\android.toolchain.cmake')) {
        $downloadedR30
    } else {
        Join-Path $cacheRoot 'sdk\ndk\r30'
    }
}
if (-not $NdkRoot) { $NdkRoot = $defaultNdkRoot }
$outputRoot = Join-Path $projectRoot 'build\android'
$temporaryRoot = Join-Path $cacheRoot 'tmp'
$javaHomeRoot = Join-Path $cacheRoot 'home'
foreach ($directory in @($cacheRoot, $outputRoot, $temporaryRoot, $javaHomeRoot, (Join-Path $cacheRoot 'downloads'))) {
    New-Item -ItemType Directory -Force -Path $directory | Out-Null
}
$env:TEMP = $temporaryRoot
$env:TMP = $temporaryRoot
$env:TMPDIR = $temporaryRoot
$env:ANDROID_HOME = $SdkRoot
$env:ANDROID_SDK_ROOT = $SdkRoot
$env:ANDROID_USER_HOME = Join-Path $cacheRoot 'android-user'
Remove-Item Env:ANDROID_SDK_HOME -ErrorAction SilentlyContinue
$env:ANDROID_AVD_HOME = Join-Path $cacheRoot 'avd'
$env:GRADLE_USER_HOME = Join-Path $cacheRoot 'gradle-user'
$env:CCACHE_DIR = Join-Path $cacheRoot 'ccache'
$env:PYTHONDONTWRITEBYTECODE = '1'
$env:JAVA_TOOL_OPTIONS = '-Duser.home="{0}" -Djava.io.tmpdir="{1}"' -f $javaHomeRoot, $temporaryRoot
$downloads = Join-Path $cacheRoot 'downloads'
$gradle = Join-Path $cacheRoot 'gradle-8.13\bin\gradle.bat'
$assets = Join-Path $projectRoot 'android\app\src\main\assets'
$firmware = Join-Path $assets 'firmware\QEMU_EFI.fd'
$firmwareHash = '8C6F15E4EBDB0424ABDE3FB48AB40B80470C776B6CA4DF244AA3BFDEE16E8958'
if (-not (Test-Path -LiteralPath $firmware) -or
    (Get-FileHash -LiteralPath $firmware -Algorithm SHA256).Hash -ne $firmwareHash) {
    throw 'Bundled UEFI firmware is missing or has an unexpected SHA256. See android/app/src/main/assets/firmware/README.md.'
}
if (-not (Test-Path -LiteralPath (Join-Path $assets 'firmware\copyright.txt'))) {
    throw 'The bundled firmware copyright and license notices are required.'
}
$driverIso = Join-Path $assets 'drivers\virtio_win.iso'
$driverHash = 'DB8DDCE4C59C1B852CDD3E2BA50081096ACCF716BF00E5D3DC7A6DF085284EF6'
if (-not (Test-Path -LiteralPath $driverIso) -or
    (Get-FileHash -LiteralPath $driverIso -Algorithm SHA256).Hash -ne $driverHash) {
    throw 'Bundled ARM64 driver ISO is missing or has an unexpected SHA256. See assets/drivers/README.md.'
}
if (-not (Test-Path -LiteralPath (Join-Path $assets 'drivers\virtio-win_license.txt'))) {
    throw 'The ARM64 driver license notice is required.'
}
$guestAgent = Join-Path $projectRoot 'scripts\guest-debug-agent.ps1'
$guestAgentAsset = Join-Path $assets 'debug\guest-agent.ps1'
if (-not (Test-Path -LiteralPath $guestAgentAsset) -or
    (Get-FileHash -LiteralPath $guestAgent -Algorithm SHA256).Hash -ne
        (Get-FileHash -LiteralPath $guestAgentAsset -Algorithm SHA256).Hash) {
    throw 'The embedded guest debug agent must match scripts/guest-debug-agent.ps1.'
}
$nativeAgentBuild = Join-Path $outputRoot 'guest-agent'
& (Join-Path $projectRoot 'scripts\build_windows_guest_agent.ps1') -OutputDirectory $nativeAgentBuild
if ($LASTEXITCODE) { throw "Windows ARM64 guest agent build failed with code $LASTEXITCODE" }
$nativeAgentAsset = Join-Path $assets 'debug\WinanVMAgent.exe'
Copy-Item -LiteralPath (Join-Path $nativeAgentBuild 'WinanVMAgent.exe') `
    -Destination $nativeAgentAsset -Force

function Invoke-Checked {
    param([string]$Program, [string[]]$Arguments)
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program exited with code $LASTEXITCODE" }
}

function Install-Archive {
    param([string]$Pattern, [string]$Destination, [string]$Expected)
    if (Test-Path -LiteralPath $Expected) { return }
    $archive = Get-ChildItem -LiteralPath $downloads -Filter $Pattern -File |
        Sort-Object Name -Descending | Select-Object -First 1
    if (-not $archive) { return }
    $workspacePrefix = [System.IO.Path]::GetFullPath($projectRoot).TrimEnd('\') + '\'
    $resolvedDestination = [System.IO.Path]::GetFullPath($Destination)
    if (-not $resolvedDestination.StartsWith($workspacePrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Automatic archive extraction stays inside $projectRoot. Existing external toolchains can be read, but are not modified."
    }
    $staging = Join-Path $temporaryRoot ([guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $staging | Out-Null
    Write-Host "Extracting $($archive.Name) on $([System.IO.Path]::GetPathRoot($staging))"
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    [System.IO.Compression.ZipFile]::ExtractToDirectory($archive.FullName, $staging)
    $children = @(Get-ChildItem -LiteralPath $staging)
    $source = if ($children.Count -eq 1 -and $children[0].PSIsContainer) { $children[0].FullName } else { $staging }
    if (-not [System.IO.Path]::GetFullPath($source).StartsWith($workspacePrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw 'Archive staging directory escaped the project.'
    }
    if (Test-Path -LiteralPath $Destination) {
        if (@(Get-ChildItem -LiteralPath $Destination -Force).Count) {
            throw "Incomplete tool directory already exists: $Destination. Check it before retrying."
        }
        foreach ($child in Get-ChildItem -LiteralPath $source -Force) {
            Move-Item -LiteralPath $child.FullName -Destination $Destination
        }
    } else {
        New-Item -ItemType Directory -Force -Path (Split-Path $Destination -Parent) | Out-Null
        Move-Item -LiteralPath $source -Destination $Destination
    }
    if (-not (Test-Path -LiteralPath $Expected)) {
        throw "Archive layout does not match the expected tool: $Expected"
    }
}

$toolchain = Join-Path $NdkRoot 'build\cmake\android.toolchain.cmake'
$androidJar = Join-Path $SdkRoot 'platforms\android-36\android.jar'
$buildTools = Join-Path $SdkRoot 'build-tools\36.0.0'
$gradleArchive = Join-Path $downloads 'gradle-8.13-bin.zip'
if (-not (Test-Path -LiteralPath $gradle) -and (Test-Path -LiteralPath $gradleArchive) -and
    (Get-FileHash -LiteralPath $gradleArchive -Algorithm SHA256).Hash -ne
        '20F1B1176237254A6FC204D8434196FA11A4CFB387567519C61556E8710AED78') {
    throw 'Gradle 8.13 archive SHA256 does not match the official distribution.'
}
Install-Archive 'gradle-8.13-bin.zip' (Join-Path $cacheRoot 'gradle-8.13') $gradle
Install-Archive $ndkArchivePattern $NdkRoot $toolchain
Install-Archive 'platform-36*.zip' (Split-Path $androidJar -Parent) $androidJar
Install-Archive 'build-tools_r36*windows*.zip' $buildTools (Join-Path $buildTools 'aapt2.exe')
Install-Archive 'commandlinetools-win-*_latest.zip' (Join-Path $SdkRoot 'cmdline-tools\latest') (Join-Path $SdkRoot 'cmdline-tools\latest\bin\sdkmanager.bat')
Install-Archive 'platform-tools*windows*.zip' (Join-Path $SdkRoot 'platform-tools') (Join-Path $SdkRoot 'platform-tools\adb.exe')
if (-not (Test-Path -LiteralPath $androidJar)) {
    $platforms = Join-Path $SdkRoot 'platforms'
    if (Test-Path -LiteralPath $platforms) {
        $platform = Get-ChildItem -LiteralPath $platforms -Directory |
            Where-Object { $_.Name -match '^android-(\d+)$' -and [int]$Matches[1] -ge 36 } |
            Sort-Object { [int]($_.Name -replace '^android-', '') } -Descending | Select-Object -First 1
        if ($platform) { $androidJar = Join-Path $platform.FullName 'android.jar' }
    }
}
if (-not (Test-Path -LiteralPath (Join-Path $buildTools 'aapt2.exe'))) {
    $versions = Join-Path $SdkRoot 'build-tools'
    if (Test-Path -LiteralPath $versions) {
        $tools = Get-ChildItem -LiteralPath $versions -Directory |
            Where-Object { $_.Name -match '^\d+\.\d+\.\d+$' -and [version]$_.Name -ge [version]'36.0.0' } |
            Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
        if ($tools) { $buildTools = $tools.FullName }
    }
}

$jdk = $env:JAVA_HOME
if (-not $jdk -or -not (Test-Path -LiteralPath (Join-Path $jdk 'bin\javac.exe'))) {
    $jdk = Split-Path (Split-Path (Get-Command javac.exe -ErrorAction Stop).Source -Parent) -Parent
}
$java = Join-Path $jdk 'bin\java.exe'
$javac = Join-Path $jdk 'bin\javac.exe'
$keytool = Join-Path $jdk 'bin\keytool.exe'
$cmake = (Get-Command cmake.exe -ErrorAction Stop).Source
$ninja = (Get-Command ninja.exe -ErrorAction Stop).Source
$required = @(
    $toolchain, $androidJar, (Join-Path $buildTools 'aapt2.exe'),
    (Join-Path $buildTools 'zipalign.exe'), (Join-Path $buildTools 'lib\d8.jar'),
    (Join-Path $buildTools 'lib\apksigner.jar'), (Join-Path $buildTools 'core-lambda-stubs.jar'),
    $java, $javac, $keytool, $gradle
)
$missing = @($required | Where-Object { -not (Test-Path -LiteralPath $_) })
if ($missing.Count) {
    $missing | ForEach-Object { Write-Host "Missing: $_" }
    throw "Download NDK r27c or r30, SDK Platform 36+, Build-Tools 36+ and gradle-8.13-bin.zip into $downloads, then run again."
}
$ndkProperties = Get-Content -LiteralPath (Join-Path $NdkRoot 'source.properties') -Raw
if ($ndkProperties -notmatch '(?m)^Pkg\.Revision\s*=\s*(27\.2\.12479018|30\.\d+\.\d+)\s*$') {
    throw 'Expected Android NDK r27c (27.2.12479018) or r30.'
}
Write-Host "SDK: $SdkRoot"
Write-Host "NDK: $NdkRoot"
Write-Host "Temporary files and Java home: $cacheRoot"
Write-Host "Output: $outputRoot"
if ($CheckOnly) { return }

$nativeBuild = Join-Path $outputRoot 'native'
Invoke-Checked $cmake @(
    '-S', (Join-Path $projectRoot 'android'), '-B', $nativeBuild, '-G', 'Ninja',
    "-DCMAKE_MAKE_PROGRAM=$ninja", "-DCMAKE_TOOLCHAIN_FILE=$toolchain",
    '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-28',
    '-DCMAKE_BUILD_TYPE=RelWithDebInfo', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON',
    '-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON'
)
Invoke-Checked $cmake @('--build', $nativeBuild, '--parallel', '4')
$inputTestClasses = Join-Path $outputRoot 'input-test-classes'
New-Item -ItemType Directory -Force -Path $inputTestClasses | Out-Null
Invoke-Checked $javac @('-encoding', 'UTF-8', '-cp', $androidJar, '-d', $inputTestClasses,
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\HidText.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\DiskImages.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\PartitionTable.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\DiskPath.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\DiskResize.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\SystemSnapshots.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\Touchpad.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\MouseButtons.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\DriverMedia.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\CoreCount.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\MemorySize.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\JitSize.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GpuProtocol.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GunyahCompatibility.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\RootGunyah.java'),
    (Join-Path $projectRoot 'tests\GunyahCompatibilityTest.java'),
    (Join-Path $projectRoot 'tests\RootGunyahTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\CpuAffinity.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\RootCpuAffinity.java'),
    (Join-Path $projectRoot 'tests\CpuAffinityTest.java'),
    (Join-Path $projectRoot 'tests\RootCpuAffinityTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\ExecutionBackend.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GunyahCrosvmConfig.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\CrosvmControlProtocol.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GunyahDiskOverlay.java'),
    (Join-Path $projectRoot 'tests\CrosvmControlProtocolTest.java'),
    (Join-Path $projectRoot 'tests\GunyahDiskOverlayTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\RfbClient.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GunyahRuntimeInstaller.java'),
    (Join-Path $projectRoot 'tests\GunyahCrosvmConfigTest.java'),
    (Join-Path $projectRoot 'tests\RfbClientTest.java'),
    (Join-Path $projectRoot 'tests\GunyahRuntimeInstallerTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\HardwareInfo.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\FramePacer.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\ScreenSelection.java'),
    (Join-Path $projectRoot 'tests\ScreenSelectionTest.java'),
    (Join-Path $projectRoot 'tests\RuntimeSettingsTest.java'),
    (Join-Path $projectRoot 'tests\HidTextTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GuestKeys.java'),
    (Join-Path $projectRoot 'tests\GuestKeysTest.java'),
    (Join-Path $projectRoot 'tests\DiskImagesTest.java'),
    (Join-Path $projectRoot 'tests\SystemSnapshotsTest.java'),
    (Join-Path $projectRoot 'tests\DiskBrowserTest.java'),
    (Join-Path $projectRoot 'tests\TouchpadTest.java'),
    (Join-Path $projectRoot 'tests\MouseButtonsTest.java'),
    (Join-Path $projectRoot 'tests\DriverMediaTest.java'))
Invoke-Checked $javac @('-encoding', 'UTF-8', '-d', $inputTestClasses,
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\VmPerformanceLog.java'),
    (Join-Path $projectRoot 'tests\VmPerformanceLogTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\GuestDebugCommand.java'),
    (Join-Path $projectRoot 'tests\GuestDebugCommandTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\PortForwardRule.java'),
    (Join-Path $projectRoot 'tests\PortForwardRuleTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\ClipboardState.java'),
    (Join-Path $projectRoot 'tests\ClipboardStateTest.java'),
    (Join-Path $projectRoot 'android\app\src\main\java\org\windowsios\android\VmStateSave.java'),
    (Join-Path $projectRoot 'tests\VmStateSaveTest.java'))
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.VmStateSaveTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.VmPerformanceLogTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.GuestDebugCommandTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.PortForwardRuleTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.ClipboardStateTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.HidTextTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.GuestKeysTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.DiskImagesTest')
$snapshotTestTemporary = Join-Path $outputRoot 'snapshot-test-tmp'
New-Item -ItemType Directory -Force -Path $snapshotTestTemporary | Out-Null
Invoke-Checked $java @("-Djava.io.tmpdir=$snapshotTestTemporary", '-ea', '-cp', $inputTestClasses,
    'org.windowsios.android.SystemSnapshotsTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.DiskBrowserTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.TouchpadTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.MouseButtonsTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.RuntimeSettingsTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.GunyahCompatibilityTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.CpuAffinityTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.GunyahCrosvmConfigTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.CrosvmControlProtocolTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.GunyahDiskOverlayTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.RfbClientTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.ScreenSelectionTest')
Invoke-Checked $java @('-ea', '-cp', $inputTestClasses, 'org.windowsios.android.DriverMediaTest', $driverIso)
$keystore = Join-Path $cacheRoot 'debug.keystore'
if (-not (Test-Path -LiteralPath $keystore)) {
    Invoke-Checked $keytool @('-genkeypair', '-keystore', $keystore, '-storepass', 'android', '-keypass', 'android',
        '-alias', 'androiddebugkey', '-dname', 'CN=Android Debug,O=Android,C=US',
        '-keyalg', 'RSA', '-keysize', '2048', '-validity', '10000', '-noprompt')
}
$jni = Join-Path $outputRoot 'jniLibs\arm64-v8a'
New-Item -ItemType Directory -Force -Path $jni | Out-Null
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libwindowsandroid.so') -Destination $jni
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libwindowsdisk.so') -Destination $jni
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libntfsresize.so') -Destination $jni
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libwindowsvulkan.so') -Destination $jni
# PIE executable packaged under lib/ so Android extracts it to nativeLibraryDir.
# It is launched explicitly by su for capability checks, never System.loadLibrary.
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libgunyah_helper.so') -Destination $jni
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libgunyah_launch.so') -Destination $jni
Copy-Item -LiteralPath (Join-Path $nativeBuild 'libcpu_affinity_helper.so') -Destination $jni
$gpuInstall = Join-Path $cacheRoot 'gpu-install\lib'
$gpuLibraries = @(
    'libadrenotools.so',
    'libhook_impl.so',
    'libmain_hook.so',
    'libvulkan_turnip.so',
    'libd3d11.so',
    'libdxgi.so',
    'libepoxy.so',
    'libvirglrenderer.so',
    'libvkd3d-proton-d3d12.so',
    'libvkd3d-proton-d3d12core.so'
)
$missingGpuLibraries = @($gpuLibraries | Where-Object {
    -not (Test-Path -LiteralPath (Join-Path $gpuInstall $_))
})
if ($missingGpuLibraries.Count) {
    throw "Android GPU libraries are missing from $gpuInstall. Run scripts/build_android_turnip.ps1 and build dxvk-native, virglrenderer and vkd3d-proton with scripts/build_android_gpu.ps1: $($missingGpuLibraries -join ', ')"
}
foreach ($gpuLibrary in $gpuLibraries) {
    Copy-Item -LiteralPath (Join-Path $gpuInstall $gpuLibrary) -Destination $jni
}
$compileSdk = (Split-Path (Split-Path $androidJar -Parent) -Leaf) -replace '^android-', ''
Write-Host 'Building Kotlin Compose / local miuix UI; Maven dependencies use Aliyun mirrors and the local Android cache.'
Invoke-Checked $gradle @('-p', (Join-Path $projectRoot 'android'), '--console=plain',
    '--rerun-tasks',
    "-PandroidCompileSdk=$compileSdk", "-PandroidBuildTools=$(Split-Path $buildTools -Leaf)",
    "-Pandroid.aapt2FromMavenOverride=$(Join-Path $buildTools 'aapt2.exe')", ':app:assembleDebug')
$apk = Join-Path $outputRoot 'windows-arm64-debug.apk'
Copy-Item -LiteralPath (Join-Path $outputRoot 'app\outputs\apk\debug\app-debug.apk') -Destination $apk
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$archive = [System.IO.Compression.ZipFile]::OpenRead($apk)
try {
    $firmwareEntry = $archive.GetEntry('assets/firmware/QEMU_EFI.fd')
    if (-not $firmwareEntry -or -not $archive.GetEntry('assets/firmware/copyright.txt')) {
        throw 'The APK must contain the firmware and notices under Android-compatible asset paths.'
    }
    $stream = $firmwareEntry.Open()
    $hasher = [System.Security.Cryptography.SHA256]::Create()
    try {
        $packedHash = [System.BitConverter]::ToString($hasher.ComputeHash($stream)).Replace('-', '')
        if ($packedHash -ne $firmwareHash) { throw 'APK firmware SHA256 does not match the bundled image.' }
    } finally {
        $stream.Dispose()
        $hasher.Dispose()
    }
    $driverEntry = $archive.GetEntry('assets/drivers/virtio_win.iso')
    if (-not $driverEntry -or -not $archive.GetEntry('assets/drivers/virtio-win_license.txt')) {
        throw 'The APK must contain the ARM64 driver ISO and its license.'
    }
    if (-not $archive.GetEntry('assets/debug/guest-agent.ps1')) {
        throw 'The APK must contain the embedded guest debug agent.'
    }
    if (-not $archive.GetEntry('assets/debug/WinanVMAgent.exe')) {
        throw 'The APK must contain the native ARM64 Windows debug service.'
    }
    foreach ($gpuLibrary in $gpuLibraries) {
        if (-not $archive.GetEntry("lib/arm64-v8a/$gpuLibrary")) {
            throw "The APK must contain lib/arm64-v8a/$gpuLibrary."
        }
    }
    if (-not $archive.GetEntry('lib/arm64-v8a/libwindowsvulkan.so') -or
        -not $archive.GetEntry('assets/gpu/AdrenoTools-LICENSE.txt') -or
        -not $archive.GetEntry('assets/gpu/DXVK-LICENSE.txt') -or
        -not $archive.GetEntry('assets/gpu/Mesa-MIT.txt')) {
        throw 'The APK must contain the shared Vulkan loader and GPU library notices.'
    }
    foreach ($diskLibrary in @('libwindowsdisk.so', 'libntfsresize.so')) {
        if (-not $archive.GetEntry("lib/arm64-v8a/$diskLibrary")) {
            throw "The APK must contain the offline disk library: $diskLibrary."
        }
    }
    if (-not $archive.GetEntry('assets/disk/NTFS-3G-COPYING.txt') -or
        -not $archive.GetEntry('assets/disk/FatFs-LICENSE.txt')) {
        throw 'The APK must contain the offline disk library notices.'
    }
    $stream = $driverEntry.Open()
    $hasher = [System.Security.Cryptography.SHA256]::Create()
    try {
        $packedHash = [System.BitConverter]::ToString($hasher.ComputeHash($stream)).Replace('-', '')
        if ($packedHash -ne $driverHash) { throw 'APK ARM64 driver ISO SHA256 mismatch.' }
    } finally {
        $stream.Dispose()
        $hasher.Dispose()
    }
} finally {
    $archive.Dispose()
}
$signer = Join-Path $buildTools 'lib\apksigner.jar'
Invoke-Checked $java @('-jar', $signer, 'verify', '--verbose', $apk)
Invoke-Checked (Join-Path $buildTools 'zipalign.exe') @('-c', '-P', '16', '4', $apk)
Write-Host "APK: $apk"
Write-Host "Device self-test: $(Join-Path $nativeBuild 'android_core_test')"
Write-Host "GPU smoke test: $(Join-Path $nativeBuild 'android_gpu_test')"
