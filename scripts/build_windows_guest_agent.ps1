param(
    [string]$OutputDirectory = (Join-Path (Split-Path $PSScriptRoot -Parent) 'build\android\guest-agent'),
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64'
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$msvc = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.50.35717'
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$sdkVersion = '10.0.26100.0'
$cl = Join-Path $msvc "bin\Hostx64\$Architecture\cl.exe"
$link = Join-Path $msvc "bin\Hostx64\$Architecture\link.exe"
foreach ($required in @($cl, $link)) {
    if (-not (Test-Path -LiteralPath $required)) { throw "Missing ARM64 tool: $required" }
}
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$source = Join-Path $projectRoot 'tools\guest-agent\WinanVMAgent.c'
$object = Join-Path $OutputDirectory 'WinanVMAgent.obj'
$binary = Join-Path $OutputDirectory 'WinanVMAgent.exe'
$env:INCLUDE = @(
    (Join-Path $msvc 'include'),
    (Join-Path $sdk "Include\$sdkVersion\ucrt"),
    (Join-Path $sdk "Include\$sdkVersion\um"),
    (Join-Path $sdk "Include\$sdkVersion\shared"),
    (Join-Path $sdk "Include\$sdkVersion\winrt"),
    (Join-Path $sdk "Include\$sdkVersion\cppwinrt")
) -join ';'
$env:LIB = @(
    (Join-Path $msvc "lib\$Architecture"),
    (Join-Path $sdk "Lib\$sdkVersion\ucrt\$Architecture"),
    (Join-Path $sdk "Lib\$sdkVersion\um\$Architecture")
) -join ';'
& $cl /nologo /TC /W4 /WX /O2 /MT /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /c $source /Fo:$object
if ($LASTEXITCODE) { throw "ARM64 compile failed with code $LASTEXITCODE" }
$windowSource = Join-Path $projectRoot 'tools\guest-agent\window_session.cpp'
$windowObject = Join-Path $OutputDirectory 'window_session.obj'
& $cl /nologo /TP /std:c++17 /EHsc /W4 /WX /O2 /MT /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /c $windowSource /Fo:$windowObject
if ($LASTEXITCODE) { throw "Window session compile failed with code $LASTEXITCODE" }
$liveObject = Join-Path $OutputDirectory 'window_live.obj'
& $cl /nologo /TP /std:c++17 /EHsc /W4 /WX /O2 /MT /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /c (Join-Path $projectRoot 'tools\guest-agent\window_live.cpp') /Fo:$liveObject
if ($LASTEXITCODE) { throw "Live window session compile failed with code $LASTEXITCODE" }
& $link /nologo /OUT:$binary $object $windowObject $liveObject advapi32.lib winhttp.lib wtsapi32.lib userenv.lib kernel32.lib user32.lib crypt32.lib windowsapp.lib d3d11.lib dxgi.lib dwmapi.lib gdi32.lib gdiplus.lib ole32.lib ws2_32.lib
if ($LASTEXITCODE) { throw "ARM64 link failed with code $LASTEXITCODE" }
Write-Host "Agent: $binary"
Write-Host "SHA256: $((Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash)"
