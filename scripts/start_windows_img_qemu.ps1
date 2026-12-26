param(
    [string]$CpuModel = 'cortex-a710',
    [ValidateRange(1, 256)][int]$CpuCount = 18,
    [ValidateRange(512, 131072)][int]$MemoryMiB = 6096,
    [ValidateRange(64, 8192)][int]$JitMiB = 4096,
    [switch]$ValidateOnly
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$recordPath = Join-Path $projectRoot 'build/desktop-port/windows-img-native-window-20261128/launch.json'
$qemuPath = 'C:\Program Files\qemu\qemu-system-aarch64.exe'
$launch = Get-Content -LiteralPath $recordPath -Raw | ConvertFrom-Json
[string[]]$runtimeArgs = $launch.arguments
$replacements = @{
    '-cpu' = $CpuModel
    '-smp' = [string]$CpuCount
    '-m' = [string]$MemoryMiB
    '-accel' = "tcg,thread=multi,tb-size=$JitMiB"
}
foreach ($key in $replacements.Keys) {
    $indices = @(for ($i = 0; $i -lt $runtimeArgs.Length; $i++) {
        if ($runtimeArgs[$i] -eq $key) { $i }
    })
    if ($indices.Count -ne 1 -or $indices[0] + 1 -ge $runtimeArgs.Length) {
        throw "Invalid saved QEMU arguments: $key"
    }
    $runtimeArgs[$indices[0] + 1] = $replacements[$key]
}
$nodes = @{}
for ($i = 0; $i -lt $runtimeArgs.Length; $i++) {
    if ($runtimeArgs[$i] -eq '-blockdev') {
        $node = $runtimeArgs[++$i] | ConvertFrom-Json
        if (-not (Test-Path -LiteralPath $node.file.filename -PathType Leaf)) {
            throw "Missing block device file: $($node.file.filename)"
        }
        $nodes[$node.'node-name'] = $node
    }
}
foreach ($name in @('firmware', 'variables', 'system')) {
    if (-not $nodes.ContainsKey($name)) { throw "Missing required block node: $name" }
}
if (-not (Test-Path -LiteralPath $qemuPath -PathType Leaf)) { throw "Missing QEMU: $qemuPath" }
if ($ValidateOnly) {
    [pscustomobject]@{
        Executable = $qemuPath; CpuModel = $CpuModel; CpuCount = $CpuCount
        MemoryMiB = $MemoryMiB; JitMiB = $JitMiB
        Firmware = $nodes.firmware.file.filename
        Variables = $nodes.variables.file.filename
        DiskOverlay = $nodes.system.file.filename
        ArgumentCount = $runtimeArgs.Length
    }
    return
}
$start = New-Object System.Diagnostics.ProcessStartInfo
$start.FileName = $qemuPath
$start.UseShellExecute = $false
if ($start.PSObject.Properties['ArgumentList']) {
    foreach ($arg in $runtimeArgs) { $start.ArgumentList.Add($arg) }
} else {
    # Windows PowerShell 5.1 needs CRT quoting to preserve blockdev JSON quotes.
    $start.Arguments = (@(foreach ($arg in $runtimeArgs) {
        $quoted = [regex]::Replace($arg, '(\\*)"', '$1$1\"')
        '"' + [regex]::Replace($quoted, '(\\+)$', '$1$1') + '"'
    }) -join ' ')
}
$process = [System.Diagnostics.Process]::Start($start)
try {
    $process.WaitForExit()
    if ($process.ExitCode) { throw "QEMU exited with code $($process.ExitCode)" }
} finally {
    $process.Dispose()
}
