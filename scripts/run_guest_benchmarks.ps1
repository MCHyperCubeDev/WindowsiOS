param(
    [string]$Binary,
    [string]$OutputDirectory,
    [string[]]$Cases,
    [ValidateRange(1, 9)][int]$Rounds = 3,
    [ValidateRange(5, 1000)][int]$TargetMs = 150,
    [switch]$Quick,
    [switch]$Settings
)
$ErrorActionPreference = 'Stop'
if (-not $Binary) {
    $Binary = Join-Path $PSScriptRoot 'winanvm-bench-arm64.exe'
    if (-not (Test-Path -LiteralPath $Binary)) {
        $Binary = Join-Path (Split-Path $PSScriptRoot -Parent) 'build\android\guest-bench\winanvm-bench-arm64.exe'
    }
}
$Binary = (Resolve-Path -LiteralPath $Binary).Path
if ($Quick) { $Rounds = 1; $TargetMs = 25 }
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path (Get-Location).Path (
        'bench-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 6))
}
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath (Join-Path $OutputDirectory 'summary.csv')) {
    throw 'Output directory already contains a report; choose a new directory.'
}
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$available = @(& $Binary --list)
if ($LASTEXITCODE) { throw 'Cannot read benchmark case list.' }
if (-not $Cases) { $Cases = @($available | Where-Object { $_ -ne 'settings_launch' }) }
if ($Settings -and $Cases -notcontains 'settings_launch') { $Cases += 'settings_launch' }
$Cases = @($Cases | Select-Object -Unique)
foreach ($caseName in $Cases) {
    if ($available -notcontains $caseName) { throw "Unknown case: $caseName" }
}
$selfTest = @(& $Binary --self-test)
if ($LASTEXITCODE) { throw 'Native benchmark self-test failed.' }
$selfTest | Set-Content -LiteralPath (Join-Path $OutputDirectory 'self-test.jsonl') -Encoding UTF8
$summary = @()
foreach ($caseName in $Cases) {
    Write-Host "Testing $caseName ..."
    $rawPath = Join-Path $OutputDirectory "$caseName.jsonl"
    $errorPath = Join-Path $OutputDirectory "$caseName.err"
    try {
        & $Binary --case $caseName --rounds $Rounds --target-ms $TargetMs `
            --work-dir $OutputDirectory 2> $errorPath |
            Set-Content -LiteralPath $rawPath -Encoding UTF8
        $nativeExit = $LASTEXITCODE
        if ($nativeExit) { throw "Native exit code $nativeExit; see $caseName.err" }
        $rows = @(Get-Content -LiteralPath $rawPath | ForEach-Object { $_ | ConvertFrom-Json })
        $samples = @($rows | Where-Object { $_.type -eq 'sample' })
        $expected = if ($caseName -eq 'settings_launch') { 1 } else { $Rounds }
        if ($samples.Count -ne $expected) { throw 'Incomplete sample rounds.' }
        foreach ($sample in $samples) {
            if ($sample.valid -ne $true -or $sample.case -ne $caseName -or
                $sample.seconds -le 0 -or $sample.value -le 0 -or
                [double]::IsNaN($sample.value) -or [double]::IsInfinity($sample.value)) {
                throw 'Benchmark result validation failed.'
            }
        }
        $values = @($samples.value | Sort-Object)
        $middle = [int][Math]::Floor($values.Count / 2)
        $median = if ($values.Count % 2) { $values[$middle] } else {
            ($values[$middle - 1] + $values[$middle]) / 2
        }
        $row = [pscustomobject]@{
            case = $caseName; status = 'ok'; rounds = $samples.Count
            median = $median; minimum = $values[0]; maximum = $values[-1]
            unit = $samples[0].unit; higher_is_better = $samples[0].higher_is_better; error = ''
        }
        Write-Host ("  {0:N3} {1}" -f $median, $row.unit)
    } catch {
        $row = [pscustomobject]@{
            case = $caseName; status = 'failed'; rounds = 0
            median = ''; minimum = ''; maximum = ''; unit = ''; higher_is_better = ''; error = $_.Exception.Message
        }
        Write-Host "  FAILED: $($row.error)"
    }
    $summary += $row
    $summary | Export-Csv -LiteralPath (Join-Path $OutputDirectory 'summary.csv') -NoTypeInformation -Encoding UTF8
}
$report = [ordered]@{
    binary_sha256 = (Get-FileHash -LiteralPath $Binary -Algorithm SHA256).Hash
    rounds = $Rounds; target_ms = $TargetMs; timing_scope = 'guest_QPC'
    cpu_threads_include_creation = $true
    direct_io_scope = 'Bypasses Windows cache; Android host cache may still apply'
    results = $summary
}
$report | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $OutputDirectory 'report.json') -Encoding UTF8
$summary | Format-Table case,status,median,unit -AutoSize
Write-Host "Report: $OutputDirectory"
if (@($summary | Where-Object { $_.status -ne 'ok' }).Count) { exit 1 }
