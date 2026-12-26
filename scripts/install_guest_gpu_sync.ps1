param(
    [string]$Restore,
    [switch]$Verify
)
$ErrorActionPreference = 'Stop'
$version = '100.6.101.58002'
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Open an administrator CMD inside the Windows VM.'
}
if ($env:PROCESSOR_ARCHITECTURE -ne 'ARM64') { throw 'Run this in native Windows ARM64 PowerShell.' }

function Get-GpuDriver {
    $device = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_1AF4&DEV_1050&*' })
    if ($device.Count -ne 1) { throw 'Expected exactly one VirtIO GPU (PCI 1AF4:1050).' }
    $properties = Get-PnpDeviceProperty -InstanceId $device[0].InstanceId -KeyName @(
        'DEVPKEY_Device_DriverInfPath', 'DEVPKEY_Device_DriverVersion', 'DEVPKEY_Device_Service'
    )
    $values = @{}
    foreach ($property in $properties) { $values[$property.KeyName] = $property.Data }
    [pscustomobject]@{
        Instance = $device[0].InstanceId
        Inf = $values.DEVPKEY_Device_DriverInfPath
        Version = $values.DEVPKEY_Device_DriverVersion
        Service = $values.DEVPKEY_Device_Service
        Status = $device[0].Status
    }
}

$before = Get-GpuDriver
$before | Out-Host
if ($Verify) {
    if ($before.Version -ne $version -or $before.Service -ne 'VioGpu3D' -or $before.Status -ne 'OK') {
        throw 'The candidate is not bound to a healthy VirtIO GPU.'
    }
    Write-Host 'Candidate driver is bound and the device reports OK. Run the DX11 shared-texture probe next.'
    return
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class GpuDriverSetup {
    [DllImport("ntdll.dll")]
    public static extern int NtQuerySystemInformation(int kind, ref CodeIntegrity info, int size, IntPtr length);
    [StructLayout(LayoutKind.Sequential)]
    public struct CodeIntegrity { public int Length; public uint Options; }
    [DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true, ExactSpelling = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool DiInstallDriverW(IntPtr parent, string inf, uint flags,
        [MarshalAs(UnmanagedType.Bool)] out bool needReboot);
}
'@

function Install-ExactInf([string]$Inf) {
    $reboot = $false
    if (-not [GpuDriverSetup]::DiInstallDriverW([IntPtr]::Zero, $Inf, 2, [ref]$reboot)) {
        throw (New-Object ComponentModel.Win32Exception([Runtime.InteropServices.Marshal]::GetLastWin32Error()))
    }
    return $reboot
}

if ($Restore) {
    $backup = (Resolve-Path -LiteralPath $Restore).Path
    $state = Get-Content -LiteralPath (Join-Path $backup 'before.json') -Raw | ConvertFrom-Json
    if ($before.Instance -ne $state.Instance) { throw 'Backup belongs to a different VirtIO GPU instance.' }
    if ($before.Version -ne $version -and $before.Version -ne $state.Version) {
        throw "Unexpected current driver version $($before.Version); refusing to replace it."
    }
    Start-Transcript -Path (Join-Path $backup 'restore.log') -Append | Out-Null
    try {
        $oldInf = @(Get-ChildItem -LiteralPath (Join-Path $backup 'Previous') -Recurse -Filter 'viogpu3d.inf' -File)
        if ($oldInf.Count -ne 1) { throw 'Expected one exported viogpu3d.inf.' }
        $restart = Install-ExactInf $oldInf[0].FullName
        $restored = Get-GpuDriver
        $restored | Out-Host
        if ($restored.Version -ne $state.Version) {
            if ($restart) { Write-Warning 'Windows requested a reboot. Verify the old version after restarting.'; return }
            throw 'Windows did not switch to the backed-up driver.'
        }
        if ($before.Version -eq $version -and $before.Inf -match '^oem\d+\.inf$' -and $before.Inf -ne $restored.Inf) {
            & pnputil.exe /delete-driver $before.Inf
            if ($LASTEXITCODE -notin 0,3010) { Write-Warning 'The candidate is still staged; it may be in use until reboot.' }
        }
        Write-Host "Previous driver $($state.Version) is selected. Restart Windows when ready."
    } finally {
        Stop-Transcript | Out-Null
    }
    return
}

$integrity = New-Object GpuDriverSetup+CodeIntegrity
$integrity.Length = 8
if ([GpuDriverSetup]::NtQuerySystemInformation(103, [ref]$integrity, 8, [IntPtr]::Zero) -ne 0 -or
    -not ($integrity.Options -band 2)) {
    throw 'Test signing is not active. Boot the existing normal Test Signing Windows entry and retry.'
}
if ($before.Version -eq $version) {
    Write-Host 'Candidate already selected; no driver changes made.'
    return
}
if ($before.Service -ne 'VioGpu3D' -or $before.Inf -notmatch '^oem\d+\.inf$') {
    throw 'The VirtIO GPU must already be using a VirtIO 3D OEM driver so it can be backed up.'
}
$driver = Join-Path $PSScriptRoot 'Driver'
$inffile = Join-Path $driver 'viogpu3d.inf'
$catalog = Join-Path $driver 'viogpu3d.cat'
$certificateFile = Join-Path $PSScriptRoot 'WindowsiOS-Triton-Sync-Test.cer'
$certificate = [Security.Cryptography.X509Certificates.X509Certificate2]::new($certificateFile)
$signature = Get-AuthenticodeSignature -LiteralPath $catalog
if ($signature.SignerCertificate.Thumbprint -ne $certificate.Thumbprint -or
    (Get-Content -LiteralPath $inffile -Raw) -notmatch ('(?m)^DriverVer\s*=\s*\d{2}/\d{2}/\d{4},' + [regex]::Escape($version) + '\s*$')) {
    throw 'Candidate INF version or catalog signer does not match.'
}

$backup = Join-Path $env:SystemDrive ('GpuDebug\TritonSync-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$previous = Join-Path $backup 'Previous'
New-Item -ItemType Directory -Path $previous -Force | Out-Null
Start-Transcript -Path (Join-Path $backup 'install.log') | Out-Null
try {
    & pnputil.exe /export-driver $before.Inf $previous
    if ($LASTEXITCODE -ne 0 -or @(Get-ChildItem -LiteralPath $previous -Recurse -Filter 'viogpu3d.inf' -File).Count -ne 1) {
        throw 'Could not export the current VirtIO driver; installation cancelled.'
    }
    $before | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $backup 'before.json') -Encoding UTF8
    $savedScript = Join-Path $backup 'install_guest_gpu_sync.ps1'
    Copy-Item -LiteralPath $PSCommandPath -Destination $savedScript
    $rollback = 'powershell -NoProfile -ExecutionPolicy Bypass -File "{0}" -Restore "{1}"' -f $savedScript, $backup
    $rollback | Set-Content -LiteralPath (Join-Path $backup 'rollback.cmd') -Encoding ASCII
    $verifyCommand = 'powershell -NoProfile -ExecutionPolicy Bypass -File "{0}" -Verify' -f $savedScript
    $verifyCommand | Set-Content -LiteralPath (Join-Path $backup 'verify.cmd') -Encoding ASCII
    Write-Host "Backup and log: $backup"
    Write-Host "Rollback: $backup\rollback.cmd"
    Write-Host "After restart: $backup\verify.cmd"

    foreach ($store in 'Root', 'TrustedPublisher') {
        Import-Certificate -FilePath $certificateFile -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
    }
    if ((Get-AuthenticodeSignature -LiteralPath $catalog).Status -ne 'Valid') {
        throw 'Catalog signature did not validate after trusting its test signer.'
    }
    $restart = Install-ExactInf $inffile
    $after = Get-GpuDriver
    $after | Out-Host
    if ($after.Version -ne $version -or $after.Service -ne 'VioGpu3D') {
        if ($restart) { Write-Warning 'Binding is pending or unchanged. Restart Windows, then run verify.cmd.'; return }
        throw 'The candidate did not bind to the VirtIO GPU. Read install.log before restarting.'
    }
    Write-Host 'Candidate driver selected. Save your work, restart Windows manually, then run verify.cmd.'
} finally {
    Stop-Transcript | Out-Null
}
