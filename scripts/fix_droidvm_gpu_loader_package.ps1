param(
    [Parameter(Mandatory = $true)][string]$InputDirectory,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [Parameter(Mandatory = $true)][string]$ZipPath,
    [string]$PackageVersion = '101.0.0.1',
    [string]$ChangeSummary = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0
$source = (Resolve-Path -LiteralPath $InputDirectory).Path
$destination = [IO.Path]::GetFullPath($OutputDirectory)
$archive = [IO.Path]::GetFullPath($ZipPath)
if (Test-Path -LiteralPath $destination) { throw "Output already exists: $destination" }
if (Test-Path -LiteralPath $archive) { throw "ZIP already exists: $archive" }
$manifest = Get-Content -LiteralPath (Join-Path $source 'manifest.json') -Raw | ConvertFrom-Json
$thumbprint = $manifest.signing.certificateThumbprint
$certificate = Get-Item -LiteralPath "Cert:\CurrentUser\My\$thumbprint"
if (-not $certificate.HasPrivateKey) { throw 'The package test certificate has no private key.' }
$kit = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0'
$inf2cat = Join-Path $kit 'x86\Inf2Cat.exe'
$signtool = Join-Path $kit 'x64\signtool.exe'
foreach ($tool in @($inf2cat, $signtool)) {
    if (-not (Test-Path -LiteralPath $tool)) { throw "Missing signing tool: $tool" }
}

New-Item -ItemType Directory -Path $destination | Out-Null
foreach ($file in [IO.Directory]::EnumerateFiles($source)) {
    if ([IO.Path]::GetExtension($file) -in @('.pfx', '.key')) {
        throw 'Private signing material must not be included in a driver package.'
    }
    [IO.File]::Copy($file, (Join-Path $destination ([IO.Path]::GetFileName($file))), $false)
}
# Both UMDs load this private basename to avoid reusing another Vulkan loader.
Copy-Item -LiteralPath (Join-Path $destination 'vulkan-1.dll') `
    -Destination (Join-Path $destination 'droidvm_vulkan.dll')

$infPath = Join-Path $destination 'virtio_wddm_rs.inf'
$inf = [IO.File]::ReadAllText($infPath)
foreach ($line in @('vulkan-1.dll=1,,', 'vulkan-1.dll,,,0')) {
    if (-not $inf.Contains($line)) { throw "Missing INF anchor: $line" }
    $privateLine = $line.Replace('vulkan-1.dll', 'droidvm_vulkan.dll')
    if (-not $inf.Contains($privateLine)) {
        $inf = $inf.Replace($line, "$line`r`n$privateLine")
    }
}
$inf = [regex]::Replace($inf, '(?m)^DriverVer=[^\r\n]+', "DriverVer=11/25/2026,$PackageVersion")
[IO.File]::WriteAllText($infPath, $inf, [Text.Encoding]::ASCII)
foreach ($name in @('Install-DroidVM-GPU.ps1', 'Verify-DroidVM-GPU.ps1')) {
    $path = Join-Path $destination $name
    $text = [IO.File]::ReadAllText($path)
    if (-not $text.Contains("'vulkan-1.dll',")) { throw "Missing loader check in $name" }
    if (-not $text.Contains("'droidvm_vulkan.dll',")) {
        $text = $text.Replace("'vulkan-1.dll',", "'vulkan-1.dll',`r`n    'droidvm_vulkan.dll',")
    }
    [IO.File]::WriteAllText($path, $text, [Text.UTF8Encoding]::new($false))
}
$notice = @'

Loader packaging correction: __PACKAGE_VERSION__ (2026-11-25)
-------------------------------------------------
Both Direct3D UMDs require droidvm_vulkan.dll in their own driver directory.
The original package included only vulkan-1.dll. This revision includes both
names, with identical bytes and the original embedded test signature, and
adds the private name to the INF and all installer/verification file checks.

Historical results from the original loader investigation: before that
correction, D3D11 and D3D12 device creation failed
with E_FAIL and "Vulkan loader unavailable: 126". After supplying the missing
DLL, Vulkan instance creation succeeded, but physical-device enumeration
still failed. DWM stability, D3D rendering, and screen output have NOT passed.
These historical observations do not validate this package's new binaries.
The exact package still requires guest rendering and screen-output tests.
'@
$notice = $notice.Replace('__PACKAGE_VERSION__', $PackageVersion)
if ($ChangeSummary) {
    $notice += "`r`n`r`nChanges in this package:`r`n$ChangeSummary`r`n"
}
Add-Content -LiteralPath (Join-Path $destination 'README.txt') -Value $notice -Encoding ASCII

foreach ($name in @('Install-DroidVM-GPU.ps1', 'Rollback-DroidVM-GPU.ps1', 'Verify-DroidVM-GPU.ps1')) {
    $errors = $null
    $tokens = $null
    [Management.Automation.Language.Parser]::ParseFile(
        (Join-Path $destination $name), [ref]$tokens, [ref]$errors) | Out-Null
    if ($errors.Count) { throw "PowerShell syntax errors in $name : $errors" }
}
$loaderHash = (Get-FileHash -LiteralPath (Join-Path $destination 'vulkan-1.dll')).Hash
if ($loaderHash -ne (Get-FileHash -LiteralPath (Join-Path $destination 'droidvm_vulkan.dll')).Hash) {
    throw 'The private and public Vulkan loader copies differ.'
}
foreach ($name in @('dx11um_virtio.dll', 'dx12um_virtio.dll')) {
    $bytes = [IO.File]::ReadAllBytes((Join-Path $destination $name))
    if (-not [Text.Encoding]::Unicode.GetString($bytes).Contains('droidvm_vulkan.dll')) {
        throw "$name does not have the expected private-loader contract."
    }
}
& $inf2cat "/driver:$destination" '/os:10_RS3_ARM64,10_NI_ARM64,10_GE_ARM64,Server2025_ARM64' /uselocaltime
if ($LASTEXITCODE) { throw "Inf2Cat failed with code $LASTEXITCODE" }
$catPath = Join-Path $destination 'virtio_wddm_rs.cat'
& $signtool sign /fd SHA256 /s My /sha1 $thumbprint $catPath
if ($LASTEXITCODE) { throw "Catalog signing failed with code $LASTEXITCODE" }

$signedFiles = @()
$verificationPending = $false
foreach ($file in [IO.Directory]::EnumerateFiles($destination)) {
    if ([IO.Path]::GetExtension($file) -notin @('.sys', '.dll', '.exe', '.cat')) { continue }
    $signature = Get-AuthenticodeSignature -LiteralPath $file
    if (-not $signature.SignerCertificate -or
        $signature.SignerCertificate.Thumbprint -ne $thumbprint) { throw "Unexpected signer: $file" }
    if ($signature.Status -eq 'Valid') {
        & $signtool verify /pa $file
        if ($LASTEXITCODE) { throw "Signature verification failed: $file" }
    } elseif ($signature.Status -eq 'UnknownError' -or $signature.Status -eq 'NotTrusted') {
        # Do not change the PC trust store. The guest installer trusts this
        # public test certificate and must verify the complete package there.
        $verificationPending = $true
    } else {
        throw "Invalid signature: $file : $($signature.Status)"
    }
    $signedFiles += [ordered]@{
        path = [IO.Path]::GetFileName($file)
        embedded = $true
        signerSubject = $signature.SignerCertificate.Subject
        signerThumbprint = $signature.SignerCertificate.Thumbprint
        hostChainStatus = [string]$signature.Status
    }
}
if (-not $verificationPending) {
    & $signtool verify /pa /c $catPath (Join-Path $destination 'droidvm_vulkan.dll')
    if ($LASTEXITCODE) { throw 'The new catalog does not authenticate the private loader.' }
}

$files = @([IO.Directory]::EnumerateFiles($destination) | Sort-Object | ForEach-Object {
    $name = [IO.Path]::GetFileName($_)
    if ($name -notin @('manifest.json', 'files.sha256.json')) {
        [ordered]@{ path = $name; size = ([IO.FileInfo]$_).Length
            sha256 = (Get-FileHash -LiteralPath $_ -Algorithm SHA256).Hash }
    }
})
$manifest.packageVersion = $PackageVersion
$manifest.driverDate = '11/25/2026'
$manifest.createdAtUtc = [DateTime]::UtcNow.ToString('o')
$manifest.signing.signedFiles = $signedFiles
$manifest.validation.guestInstall = 'PENDING installation and verification of this exact package'
$manifest.validation | Add-Member -NotePropertyName authenticode `
    -NotePropertyValue $(if ($verificationPending) { 'PENDING guest verification; PC test root is not trusted' } else { 'PASS' }) -Force
$manifest.validation.d3d11ResourceReadback = 'PENDING guest clear/copy/map test with this package'
$manifest.validation.d3d12SubmitAndFence = 'PENDING guest submit/fence/readback test with this package'
$manifest.validation.desktopStability = 'PENDING live guest desktop and internal output capture'
$manifest.files = $files
$manifest | Add-Member -NotePropertyName loaderCorrection -NotePropertyValue ([ordered]@{
    requiredName = 'droidvm_vulkan.dll'
    sourceName = 'vulkan-1.dll'
    identicalBytes = $true
    guestBefore = 'Vulkan loader unavailable: 126'
    historicalGuestAfter = 'Original loader fix created a Vulkan instance; enumeration still failed then'
    infCatalogMembership = $(if ($verificationPending) { 'PENDING guest signature verification' } else { 'PASS' })
}) -Force
$manifest | Add-Member -NotePropertyName changeSummary -NotePropertyValue $ChangeSummary -Force
$manifest | ConvertTo-Json -Depth 12 |
    Set-Content -LiteralPath (Join-Path $destination 'manifest.json') -Encoding UTF8
[ordered]@{ schemaVersion = 1; algorithm = 'SHA-256'
    generatedAtUtc = [DateTime]::UtcNow.ToString('o'); files = $files } |
    ConvertTo-Json -Depth 5 |
    Set-Content -LiteralPath (Join-Path $destination 'files.sha256.json') -Encoding UTF8

Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($destination, $archive)
$zip = [IO.Compression.ZipFile]::OpenRead($archive)
try {
    foreach ($entry in $zip.Entries) {
        if ($entry.FullName -match '[^\x20-\x7e]') { throw "Non-ASCII ZIP entry: $($entry.FullName)" }
    }
} finally { $zip.Dispose() }
Write-Host "Package: $destination"
Write-Host "ZIP: $archive"
Write-Host "SHA256: $((Get-FileHash -LiteralPath $archive).Hash)"
