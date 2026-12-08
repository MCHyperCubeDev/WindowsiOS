param(
    [Parameter(Mandatory = $true)]
    [string]$BaseUrl,

    [Parameter(Mandatory = $true)]
    [string]$Token,

    [string]$AgentPath,

    [int]$TimeoutSeconds = 180
)

$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($AgentPath)) {
    $AgentPath = Join-Path $PSScriptRoot '..\..\build\android\guest-agent\WinanVMAgent.exe'
}
if (-not (Test-Path -LiteralPath $AgentPath)) {
    throw "Agent binary not found: $AgentPath"
}

$base = $BaseUrl.TrimEnd('/')
$headers = @{ Authorization = "Bearer $Token" }
$agentBytes = [IO.File]::ReadAllBytes($AgentPath)
$agentHash = (Get-FileHash -LiteralPath $AgentPath -Algorithm SHA256).Hash
$agentB64 = [Convert]::ToBase64String($agentBytes)

$guestCommand = @'
$directory = 'C:\ProgramData\WinanVMAgent'
$current = Join-Path $directory 'WinanVMAgent.exe'
$next = Join-Path $directory 'WinanVMAgent.next.exe'
$helper = Join-Path $directory 'WinanVMAgent.update.exe'
$taskName = 'WinanVMAgentSelfUpdate'
$expectedHash = '__AGENT_HASH__'
$agentBytes = [Convert]::FromBase64String('__AGENT_B64__')
$actualHash = (Get-FileHash -InputStream ([IO.MemoryStream]::new($agentBytes)) -Algorithm SHA256).Hash
if ($actualHash -ne $expectedHash) { throw "Downloaded agent hash mismatch: $actualHash" }
[IO.File]::WriteAllBytes($next,$agentBytes)
Copy-Item -LiteralPath $next -Destination $helper -Force
$action = New-ScheduledTaskAction -Execute $helper -Argument (
    '--apply-update "' + $current + '" "' + $next + '"')
$principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' `
    -LogonType ServiceAccount -RunLevel Highest
Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Force |
    Out-Null
Start-ScheduledTask -TaskName $taskName
"Self-update dispatched: $expectedHash"
'@

$guestCommand = $guestCommand.
    Replace('__AGENT_HASH__', $agentHash).
    Replace('__AGENT_B64__', $agentB64)
$payload = @{
    shell = 'powershell'
    command = $guestCommand
    timeout_seconds = $TimeoutSeconds
} | ConvertTo-Json -Compress

$queued = Invoke-RestMethod -Method Post -Uri "$base/queue" -Headers $headers `
    -ContentType 'application/json' -Body $payload -TimeoutSec 30
$deadline = (Get-Date).AddSeconds($TimeoutSeconds + 60)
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

if (-not $result) { throw "Self-update task $($queued.id) timed out." }
if ($result.exit_code -ne 0) {
    throw "Self-update dispatch failed with exit code $($result.exit_code): $($result.stderr)"
}

[pscustomobject]@{
    task_id = $queued.id
    agent_sha256 = $agentHash
    stdout = $result.stdout
    stderr = $result.stderr
} | ConvertTo-Json -Depth 3
