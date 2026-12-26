param(
    [Parameter(Mandatory = $true)]
    [string]$BaseUrl,

    [Parameter(Mandatory = $true)]
    [string]$Token,

    [Parameter(Mandatory = $true)]
    [string]$Script,

    [switch]$CaptureScreen,

    [string]$OutputImage,

    [int]$TimeoutSeconds = 120
)

$ErrorActionPreference = 'Stop'
if ($CaptureScreen -and [string]::IsNullOrWhiteSpace($OutputImage)) {
    throw 'OutputImage is required with CaptureScreen.'
}

$captureBlock = @'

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

$guestCommand = $Script
if ($CaptureScreen) { $guestCommand += $captureBlock }
$base = $BaseUrl.TrimEnd('/')
$headers = @{ Authorization = "Bearer $Token" }
$payload = @{
    shell = 'interactive'
    command = $guestCommand
    timeout_seconds = $TimeoutSeconds
} | ConvertTo-Json -Compress

$queued = Invoke-RestMethod -Method Post -Uri "$base/queue" -Headers $headers `
    -ContentType 'application/json' -Body $payload -TimeoutSec 15
$deadline = (Get-Date).AddSeconds($TimeoutSeconds + 45)
$result = $null
while ((Get-Date) -lt $deadline) {
    try {
        $result = Invoke-RestMethod -Uri "$base/result/$($queued.id)" -Headers $headers `
            -TimeoutSec 10
        break
    }
    catch {
        if ($_.Exception.Response.StatusCode.value__ -ne 404) { throw }
    }
    Start-Sleep -Seconds 2
}

if (-not $result) { throw "Interactive task $($queued.id) timed out." }
if ($result.exit_code -ne 0) {
    throw "Interactive task failed with exit code $($result.exit_code): $($result.stderr)"
}

$stdout = $result.stdout
if ($CaptureScreen) {
    $match = [regex]::Match($stdout, '(?s)WINDOWSIOS_IMAGE_BASE64\r?\n([A-Za-z0-9+/=]+)\s*$')
    if (-not $match.Success) { throw 'Interactive task completed without an image.' }
    $stdout = $stdout.Substring(0, $match.Index).TrimEnd()
    $parent = Split-Path -Parent $OutputImage
    if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    [IO.File]::WriteAllBytes($OutputImage, [Convert]::FromBase64String($match.Groups[1].Value))
    Get-Item -LiteralPath $OutputImage | Select-Object FullName, Length, LastWriteTime
}

[pscustomobject]@{
    task_id = $queued.id
    stdout = $stdout
    stderr = $result.stderr
    timed_out = $result.timed_out
} | ConvertTo-Json -Depth 3
