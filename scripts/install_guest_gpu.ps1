param()
$ErrorActionPreference = 'Stop'
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Start-Process powershell.exe -Verb RunAs -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f $PSCommandPath))
    exit
}
if ([Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine') -ne 'ARM64') {
    throw 'This package requires Windows ARM64.'
}
$driver = Join-Path $PSScriptRoot 'Driver'
$manifest = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'files.sha256.json') -Raw | ConvertFrom-Json
foreach ($item in $manifest) {
    if ($item.Name -notmatch '^[A-Za-z0-9_.-]+$') { throw 'Invalid package manifest.' }
    $file = Join-Path $driver $item.Name
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $item.Hash) {
        throw "Package integrity check failed: $($item.Name)"
    }
}
foreach ($name in @('viogpu3d.sys', 'viogpu3d.cat')) {
    $signature = Get-AuthenticodeSignature -LiteralPath (Join-Path $driver $name)
    if ($signature.Status -ne 'Valid') { throw "Driver signature is not valid: $name ($($signature.Status))" }
}
$backup = Join-Path $env:SystemDrive ('GpuDebug\install-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Path $backup -Force | Out-Null
Start-Transcript -Path (Join-Path $backup 'install.log') | Out-Null
try {
    Write-Host 'Installing VirtIO GPU ARM64 v0.6, dated 2026-11-17.'
    Write-Host "Backup and log: $backup"
    & bcdedit.exe /export (Join-Path $backup 'before.bcd')
    if ($LASTEXITCODE -ne 0) { throw 'Could not back up the boot configuration. Installation cancelled.' }
    & pnputil.exe /enum-drivers | Out-File (Join-Path $backup 'drivers-before.txt') -Encoding utf8
    & reg.exe export HKLM\SYSTEM\CurrentControlSet\Services\VioGpu3D (Join-Path $backup 'VioGpu3D.reg') /y
    & reg.exe export HKLM\SYSTEM\CurrentControlSet\Services\vgpusrv (Join-Path $backup 'vgpusrv.reg') /y
    $class = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
    $infNames = @(Get-ChildItem -LiteralPath $class -ErrorAction SilentlyContinue |
        ForEach-Object { (Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue).InfPath } |
        Where-Object { $_ -match '^oem\d+\.inf$' } | Sort-Object -Unique)
    foreach ($inf in $infNames) {
        $export = Join-Path $backup $inf
        New-Item -ItemType Directory -Path $export | Out-Null
        & pnputil.exe /export-driver $inf $export
        if ($LASTEXITCODE -ne 0) { throw "Could not back up $inf. Installation cancelled." }
    }
    & pnputil.exe /add-driver (Join-Path $driver 'viogpu3d.inf') /install
    $result = $LASTEXITCODE
    if ($result -ne 0 -and $result -ne 3010) { throw "pnputil failed, exit code $result. Read install.log." }
    & pnputil.exe /enum-devices /class Display /drivers |
        Out-File (Join-Path $backup 'display-after.txt') -Encoding utf8
    Write-Host ''
    Write-Host 'pnputil completed. Read its output to confirm whether the device was updated.'
    Write-Host 'Save your work, then restart Windows normally when ready.'
    Write-Host 'If Windows still crashes, use the existing GPU Recovery / Safe Mode entry.'
    Write-Host 'This script does not reboot Windows or change signature enforcement.'
} finally {
    Stop-Transcript | Out-Null
}
