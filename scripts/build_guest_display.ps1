param(
    [string]$OutputDirectory = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $root 'build\android\guest-display' }
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$OutputDirectory = (Resolve-Path -LiteralPath $OutputDirectory).Path
$msvc = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.50.35717'
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$version = '10.0.26100.0'
$savedInclude, $savedLib = $env:INCLUDE, $env:LIB
try {
    $env:INCLUDE = "$msvc\include;$sdk\Include\$version\ucrt;$sdk\Include\$version\um;$sdk\Include\$version\shared"
    foreach ($arch in @('x64', 'arm64')) {
        $compiler = Join-Path $msvc "bin\Hostx64\$arch\cl.exe"
        $env:LIB = "$msvc\lib\$arch;$sdk\Lib\$version\ucrt\$arch;$sdk\Lib\$version\um\$arch"
        $source = Join-Path $root 'tools\guest-display\guest-display.c'
        $binary = Join-Path $OutputDirectory "guest-display-$arch.exe"
        & $compiler /nologo /TC /std:c11 /W4 /WX /O2 /MT /DUNICODE /D_UNICODE `
            /D_WIN32_WINNT=0x0A00 $source "/Fo$OutputDirectory\guest-display-$arch.obj" `
            "/Fe$binary" /link user32.lib advapi32.lib
        if ($LASTEXITCODE) { throw "Display helper build failed ($arch): $LASTEXITCODE" }
        if ($arch -eq 'x64') {
            & $compiler /nologo /TC /std:c11 /W4 /WX /O2 /MT /DUNICODE /D_UNICODE `
                /D_WIN32_WINNT=0x0A00 /UNDEBUG (Join-Path $root 'tests\test_guest_display.c') `
                "/Fo$OutputDirectory\test_guest_display.obj" "/Fe$OutputDirectory\test_guest_display.exe" `
                /link user32.lib advapi32.lib
            if ($LASTEXITCODE) { throw "Display helper test build failed: $LASTEXITCODE" }
            & (Join-Path $OutputDirectory 'test_guest_display.exe')
            if ($LASTEXITCODE) { throw "Display helper test failed: $LASTEXITCODE" }
        }
    }
} finally {
    $env:INCLUDE, $env:LIB = $savedInclude, $savedLib
}
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'set_guest_gpu_display.ps1') -Destination $OutputDirectory -Force
$arm64 = Join-Path $OutputDirectory 'guest-display-arm64.exe'
$hash = (Get-FileHash -LiteralPath $arm64).Hash
$payload = [Convert]::ToBase64String([IO.File]::ReadAllBytes($arm64))
$agentScript = @'
param([switch]$QueryOnly)
$ErrorActionPreference = 'Stop'
$directory = Join-Path $env:ProgramData ('WindowsiOS\DisplayRepair\' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $directory -Force | Out-Null
$helper = Join-Path $directory 'guest-display-arm64.exe'
$backup = Join-Path $directory 'before.bin'
[IO.File]::WriteAllBytes($helper, [Convert]::FromBase64String('__PAYLOAD__'))
if ((Get-FileHash -LiteralPath $helper).Hash -ne '__SHA256__') {
    throw 'Display helper SHA256 mismatch.'
}
& $helper --query $backup
if ($LASTEXITCODE) { throw "Console query failed: $LASTEXITCODE. No topology changes made." }
if (-not $QueryOnly) {
    & $helper --apply $backup
    if ($LASTEXITCODE) { throw "Apply failed: $LASTEXITCODE. Read the native rollback result above. Backup: $backup" }
    Write-Host "Restore during this Windows boot: & '$helper' --restore '$backup'"
    Write-Host 'Check the GPU lock screen and Android Surface; API success alone is not pixel verification.'
}
'@
$agentScript = $agentScript.Replace('__PAYLOAD__', $payload).Replace('__SHA256__', $hash)
$agentPath = Join-Path $OutputDirectory 'repair_gpu_display_agent.ps1'
Set-Content -LiteralPath $agentPath -Value $agentScript -Encoding utf8
$readme = Join-Path $OutputDirectory 'README.md'
Copy-Item -LiteralPath (Join-Path $root 'docs\console-gpu-display-repair.md') -Destination $readme -Force
foreach ($script in @($agentPath, (Join-Path $OutputDirectory 'set_guest_gpu_display.ps1'))) {
    $tokens = $null
    $parseErrors = $null
    [Management.Automation.Language.Parser]::ParseFile($script, [ref]$tokens, [ref]$parseErrors) | Out-Null
    if ($parseErrors.Count) { throw "PowerShell syntax errors in $script : $parseErrors" }
}
$archive = Join-Path $OutputDirectory 'console-gpu-display-repair-arm64.zip'
Compress-Archive -LiteralPath @(
    $arm64, $agentPath, $readme, (Join-Path $OutputDirectory 'set_guest_gpu_display.ps1')
) -DestinationPath $archive -Force
Get-FileHash -LiteralPath $arm64, $archive
