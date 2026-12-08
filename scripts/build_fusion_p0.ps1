param(
    [string]$ApplicationId = 'org.windowsios.android'
)
$ErrorActionPreference = 'Stop'
$fusionRoot = Split-Path $PSScriptRoot -Parent
if ($ApplicationId -notmatch '^[A-Za-z][A-Za-z0-9_.]+$') { throw 'Invalid application ID' }
$fusionOutput = Join-Path $fusionRoot 'build\android\fusion-p0'
New-Item -ItemType Directory -Force -Path $fusionOutput | Out-Null
& (Join-Path $PSScriptRoot 'build_windows_guest_agent.ps1') -OutputDirectory (Join-Path $fusionOutput 'arm64')
if ($LASTEXITCODE) { throw 'Agent build failed' }
Copy-Item -LiteralPath (Join-Path $fusionOutput 'arm64\WinanVMAgent.exe') -Destination (Join-Path $fusionRoot 'android\app\src\main\assets\debug\WinanVMAgent.exe') -Force
$env:ANDROID_HOME = Join-Path $fusionRoot '.cache\android\sdk'
$env:ANDROID_SDK_ROOT = $env:ANDROID_HOME
$env:GRADLE_USER_HOME = Join-Path $fusionRoot '.cache\android\gradle-user'
$env:TEMP = Join-Path $fusionRoot '.cache\android\tmp'
$env:TMP = $env:TEMP
$fusionClasses = Join-Path $fusionOutput 'java-tests'
New-Item -ItemType Directory -Force -Path $fusionClasses | Out-Null
& javac -encoding UTF-8 -d $fusionClasses (Join-Path $fusionRoot 'android\app\src\main\java\org\windowsios\android\FusionProtocol.java') (Join-Path $fusionRoot 'tests\FusionProtocolTest.java')
if ($LASTEXITCODE) { throw 'Protocol test compile failed' }
& java -ea -cp $fusionClasses org.windowsios.android.FusionProtocolTest
if ($LASTEXITCODE) { throw 'Protocol tests failed' }
& python -m unittest discover -s (Join-Path $fusionRoot 'tests') -p test_vm_cli.py
if ($LASTEXITCODE) { throw 'CLI tests failed' }
$fusionAapt = Join-Path $env:ANDROID_HOME 'build-tools\36.0.0\aapt2.exe'
& (Join-Path $fusionRoot '.cache\android\gradle-8.13\bin\gradle.bat') -p (Join-Path $fusionRoot 'android') --offline --no-daemon "-PandroidApplicationId=$ApplicationId" "-Pandroid.aapt2FromMavenOverride=$fusionAapt" :app:assembleDebug
if ($LASTEXITCODE) { throw 'APK build failed' }
$fusionApk = Join-Path $fusionOutput "windows-arm64-fusion-p0-$ApplicationId.apk"
Copy-Item -LiteralPath (Join-Path $fusionRoot 'build\android\app\outputs\apk\debug\app-debug.apk') -Destination $fusionApk -Force
$fusionBuildTools = Split-Path $fusionAapt -Parent
& java -jar (Join-Path $fusionBuildTools 'lib\apksigner.jar') verify --verbose $fusionApk
if ($LASTEXITCODE) { throw 'APK signature verification failed' }
& (Join-Path $fusionBuildTools 'zipalign.exe') -c -P 16 4 $fusionApk
if ($LASTEXITCODE) { throw 'APK 16 KiB alignment verification failed' }
Get-FileHash -LiteralPath $fusionApk -Algorithm SHA256
Write-Host "APK: $fusionApk"
