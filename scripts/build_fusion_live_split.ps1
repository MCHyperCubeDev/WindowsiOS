param(
    [string]$ApplicationId = 'com.antutu.ABenchMark',
    [string]$BaseApk = 'build/android/fusion-p0/windows-arm64-fusion-p0-com.antutu.ABenchMark.apk',
    [switch]$InstallLive,
    [string]$Serial,
    [ValidateRange(1, 65535)][int]$Port = 5038
)
$ErrorActionPreference = 'Stop'
if ($ApplicationId -notmatch '^[A-Za-z][A-Za-z0-9_.]+$') { throw 'Invalid application ID' }
$root = Split-Path $PSScriptRoot -Parent
$out = Join-Path $root 'build/android/fusion-live'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$tools = Join-Path $root '.cache/android/sdk/build-tools/36.0.0'
$sdk = Join-Path $root '.cache/android/sdk/platforms/android-36/android.jar'
$source = Join-Path $root 'android/app/src/main/java/org/windowsios/android'
$base = (Resolve-Path -LiteralPath (Join-Path $root $BaseApk)).Path
$badging = & "$tools/aapt2.exe" dump badging $base
if ($LASTEXITCODE -or $badging[0] -notmatch "name='$([regex]::Escape($ApplicationId))' versionCode='(\d+)'") {
    throw 'Base APK package/version not recognized'
}
$version = $Matches[1]
$classes = Join-Path $out 'classes'
$dex = Join-Path $out 'dex'
New-Item -ItemType Directory -Force -Path $classes, $dex | Out-Null
$names = @('FusionLiveService', 'FusionLaunchActivity', 'FusionWindowLayout', 'FusionProtocol')
$sources = foreach ($name in $names) { Join-Path $source "$name.java" }
& javac -encoding UTF-8 --release 8 -classpath $sdk -d $classes @sources "$root/tests/FusionWindowLayoutTest.java"
if ($LASTEXITCODE) { throw 'Live feature Java compile failed' }
& java -ea -cp $classes org.windowsios.android.FusionWindowLayoutTest
if ($LASTEXITCODE) { throw 'Live feature geometry checks failed' }
$inputs = Get-ChildItem -LiteralPath "$classes/org/windowsios/android" -File |
    Where-Object { $_.Name -notmatch '^FusionProtocol|^FusionWindowLayoutTest' } | Select-Object -ExpandProperty FullName
& "$tools/d8.bat" --min-api 28 --lib $sdk --classpath $classes --output $dex @inputs
if ($LASTEXITCODE) { throw 'Live feature dex compile failed' }
$manifest = @"
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="$ApplicationId"
    split="fusion_live" android:isFeatureSplit="true" android:versionCode="$version">
  <uses-sdk android:minSdkVersion="28" android:targetSdkVersion="35" />
  <application android:hasCode="true">
    <activity android:name="org.windowsios.android.FusionLaunchActivity" android:process=":fusion"
      android:exported="true" android:permission="android.permission.DUMP"
      android:excludeFromRecents="true" android:theme="@android:style/Theme.NoDisplay" />
    <service android:name="org.windowsios.android.FusionLiveService" android:process=":fusion"
      android:exported="false" android:foregroundServiceType="specialUse">
      <property android:name="android.app.PROPERTY_SPECIAL_USE_FGS_SUBTYPE"
        android:value="Displays user-requested Windows application windows over Android apps." />
    </service>
  </application>
</manifest>
"@
Set-Content -LiteralPath "$out/AndroidManifest.xml" -Value $manifest -Encoding utf8
& "$tools/aapt2.exe" link --manifest "$out/AndroidManifest.xml" -I $sdk -I $base -o "$out/unsigned.apk"
if ($LASTEXITCODE) { throw 'Live feature resource link failed' }
@'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], 'a') as apk:
    apk.write(sys.argv[2], 'classes.dex', compress_type=zipfile.ZIP_DEFLATED)
'@ | python - "$out/unsigned.apk" "$dex/classes.dex"
if ($LASTEXITCODE) { throw 'Live feature dex packaging failed' }
& "$tools/zipalign.exe" -f 4 "$out/unsigned.apk" "$out/aligned.apk"
if ($LASTEXITCODE) { throw 'Live feature alignment failed' }
$apk = Join-Path $out 'fusion_live.apk'
& java -jar "$tools/lib/apksigner.jar" sign --ks "$root/.cache/android/debug.keystore" --ks-pass pass:android `
    --key-pass pass:android --ks-key-alias androiddebugkey --out $apk "$out/aligned.apk"
if ($LASTEXITCODE) { throw 'Live feature signing failed' }
& java -jar "$tools/lib/apksigner.jar" verify --verbose $apk
if ($LASTEXITCODE) { throw 'Live feature signature check failed' }
if ($InstallLive) {
    if (-not $Serial) { throw 'Specify -Serial for live installation' }
    $adb = Join-Path $root '.cache/android/sdk/platform-tools/adb.exe'
    $adbArgs = @('-P', "$Port", '-s', $Serial)
    $before = & $adb @adbArgs shell pidof "${ApplicationId}:vm"
    $remote = '/data/local/tmp/windowsios-fusion-live.apk'
    & $adb @adbArgs push $apk $remote
    if ($LASTEXITCODE) { throw 'Live feature upload failed' }
    $created = & $adb @adbArgs shell cmd package install-create -r --dont-kill -p $ApplicationId
    if ($LASTEXITCODE -or ($created -join '') -notmatch '\[(\d+)\]') { throw "Cannot create inherited install: $created" }
    $session = $Matches[1]
    try {
        $written = & $adb @adbArgs shell cmd package install-write $session fusion_live $remote
        if ($LASTEXITCODE -or ($written -join '') -notmatch 'Success') { throw "Live feature write failed: $written" }
        $committed = & $adb @adbArgs shell cmd package install-commit $session
        if ($LASTEXITCODE -or ($committed -join '') -notmatch 'Success') { throw "Live feature commit failed: $committed" }
    } catch {
        & $adb @adbArgs shell cmd package install-abandon $session
        throw
    }
    $after = & $adb @adbArgs shell pidof "${ApplicationId}:vm"
    if ($before -and ($before -join '') -ne ($after -join '')) { throw "VM PID changed during feature install: $before -> $after" }
    Write-Host "PASS: live feature installed; VM PID preserved ($after)"
}
Get-FileHash -LiteralPath $apk
