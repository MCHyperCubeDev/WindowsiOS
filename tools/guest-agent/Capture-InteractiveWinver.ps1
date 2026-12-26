param(
    [Parameter(Mandatory = $true)]
    [string]$BaseUrl,

    [Parameter(Mandatory = $true)]
    [string]$Token,

    [string]$OutputImage =
        'G:\GitHub\WindowsiOS\build\android\debug\system-user-session-winver.png',

    [int]$TimeoutSeconds = 120
)

$ErrorActionPreference = 'Stop'
$interactiveSource = @'
Start-Process -FilePath 'C:\Windows\System32\winver.exe'
Start-Sleep -Seconds 3
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$bounds = [System.Windows.Forms.SystemInformation]::VirtualScreen
$bitmap = New-Object System.Drawing.Bitmap $bounds.Width,$bounds.Height
$graphics = [System.Drawing.Graphics]::FromImage($bitmap)
try {
    $graphics.CopyFromScreen($bounds.Location,[System.Drawing.Point]::Empty,$bounds.Size)
    $stream = New-Object IO.MemoryStream
    try {
        $bitmap.Save($stream,[System.Drawing.Imaging.ImageFormat]::Png)
        [Console]::Out.WriteLine('WINDOWSIOS_IMAGE_BASE64')
        [Console]::Out.WriteLine([Convert]::ToBase64String($stream.ToArray()))
    }
    finally {
        $stream.Dispose()
    }
}
finally {
    $graphics.Dispose()
    $bitmap.Dispose()
}
'@

$sourceB64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($interactiveSource))
$guestCommand = @'
$path = 'C:\ProgramData\WinanVMAgent\Work\interactive-ui-capture.ps1'
[IO.File]::WriteAllBytes($path,[Convert]::FromBase64String('__SOURCE_B64__'))
& 'C:\ProgramData\WinanVMAgent\WinanVMAgent.exe' --interactive-script $path 120
exit $LASTEXITCODE
'@.Replace('__SOURCE_B64__', $sourceB64)

$base = $BaseUrl.TrimEnd('/')
$headers = @{ Authorization = "Bearer $Token" }
$payload = @{
    shell = 'powershell'
    command = $guestCommand
    timeout_seconds = $TimeoutSeconds
} | ConvertTo-Json -Compress
$queued = Invoke-RestMethod -Method Post -Uri "$base/queue" -Headers $headers `
    -ContentType 'application/json' -Body $payload -TimeoutSec 30
Write-Output "Task: $($queued.id)"
$deadline = (Get-Date).AddSeconds($TimeoutSeconds + 45)
$result = $null
while ((Get-Date) -lt $deadline) {
    try {
        $result = Invoke-RestMethod -Uri "$base/result/$($queued.id)" -Headers $headers `
            -TimeoutSec 10
        break
    }
    catch {
        $statusCode = if ($_.Exception.Response) {
            $_.Exception.Response.StatusCode.value__
        } else {
            0
        }
        if ($statusCode -ne 0 -and $statusCode -ne 404) { throw }
    }
    Start-Sleep -Seconds 2
}

if (-not $result) { throw "Interactive capture task $($queued.id) timed out." }
if ($result.exit_code -ne 0) {
    throw "Interactive capture failed with exit code $($result.exit_code): $($result.stderr)"
}
$match = [regex]::Match($result.stdout, '(?s)WINDOWSIOS_IMAGE_BASE64\r?\n([A-Za-z0-9+/=]+)\s*$')
if (-not $match.Success) {
    throw "Interactive capture returned no image.`n$($result.stdout)`n$($result.stderr)"
}

$parent = Split-Path -Parent $OutputImage
if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
[IO.File]::WriteAllBytes($OutputImage, [Convert]::FromBase64String($match.Groups[1].Value))
[pscustomobject]@{
    task_id = $queued.id
    output = (Get-Item -LiteralPath $OutputImage).FullName
    length = (Get-Item -LiteralPath $OutputImage).Length
    sha256 = (Get-FileHash -LiteralPath $OutputImage -Algorithm SHA256).Hash
} | ConvertTo-Json
