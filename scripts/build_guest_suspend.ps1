param()
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$version = '10.0.26100.0'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$visualStudio = & $vswhere -latest -products '*' -property installationPath
$toolset = Get-ChildItem -LiteralPath (Join-Path $visualStudio 'VC\Tools\MSVC') -Directory |
    Sort-Object Name -Descending | Select-Object -First 1
if (-not $toolset) { throw 'Visual C++ headers are required to build the guest helper.' }
$output = Join-Path $root 'build\android\guest-suspend'
New-Item -ItemType Directory -Force -Path $output | Out-Null
$object = Join-Path $output 'guest_suspend.obj'
$executable = Join-Path $output 'windowsios-suspend-arm64.exe'
& (Join-Path $toolset.FullName 'bin\Hostx64\arm64\cl.exe') /nologo /c /O2 /GS- /Oi- /W4 /WX /std:c11 `
    "/I$($toolset.FullName)\include" `
    "/I$sdk\Include\$version\um" "/I$sdk\Include\$version\shared" "/I$sdk\Include\$version\ucrt" `
    "/Fo$object" (Join-Path $root 'tools\guest-suspend\guest_suspend.c')
if ($LASTEXITCODE) { throw 'Guest suspend helper compilation failed.' }
& lld-link.exe /nologo /machine:arm64 /subsystem:windows /entry:mainCRTStartup /nodefaultlib `
    "/out:$executable" $object "/libpath:$sdk\Lib\$version\um\arm64" kernel32.lib cfgmgr32.lib
if ($LASTEXITCODE) { throw 'Guest suspend helper link failed.' }
Copy-Item -LiteralPath (Join-Path $root 'tools\guest-suspend\install.cmd') -Destination $output
Write-Host "Guest helper: $executable"
