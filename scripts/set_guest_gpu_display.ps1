param(
    [ValidateSet('Query', 'Apply', 'Restore')]
    [string]$Action = 'Apply',
    [string]$BackupPath = '',
    [string]$HelperPath = ''
)
$ErrorActionPreference = 'Stop'

if (-not $HelperPath) {
    $local = Join-Path $PSScriptRoot 'guest-display-arm64.exe'
    $built = Join-Path (Split-Path $PSScriptRoot -Parent) 'build\android\guest-display\guest-display-arm64.exe'
    $HelperPath = if (Test-Path -LiteralPath $local) { $local } else { $built }
}
if (-not (Test-Path -LiteralPath $HelperPath)) {
    throw 'Build the native helper with scripts/build_guest_display.ps1, or place guest-display-arm64.exe beside this script.'
}
if (-not $BackupPath) {
    if ($Action -eq 'Restore') { throw 'Restore requires the backup path printed by Apply (same Windows boot).' }
    $BackupPath = Join-Path $env:TEMP ('windowsios-display-' + [guid]::NewGuid().ToString('N') + '.bin')
}
$BackupPath = [IO.Path]::GetFullPath($BackupPath)
if ($BackupPath.Contains('"')) { throw 'Invalid backup path.' }

# A LocalSystem debug-agent invocation is routed to the console, including its lock screen.
& $HelperPath ('--' + $Action.ToLowerInvariant()) $BackupPath
$result = $LASTEXITCODE
if ($result -ne 0) {
    throw "Console display operation failed: $result. Read the native log for the rollback result; keep the backup for recovery."
}
if ($Action -eq 'Apply') {
    Write-Host "Previous layout: $BackupPath"
    Write-Host "Restore during this Windows boot: .\set_guest_gpu_display.ps1 -Action Restore -BackupPath '$BackupPath'"
    Write-Host 'The output topology is verified. Check actual GPU lock-screen/desktop pixels separately.'
}
