param(
    [string]$ServerUrl = '__SERVER_URL__',
    [string]$Token = '__DEBUG_TOKEN__',
    [string]$WorkDirectory = 'C:\GpuDebug'
)

$ErrorActionPreference = 'Stop'
# The emulator gateway must bypass any guest system proxy.
[Net.WebRequest]::DefaultWebProxy = $null
if ($ServerUrl -notmatch '^https?://' -or $Token.Length -lt 32) {
    throw 'Set ServerUrl and Token, or download the configured script from the debug server.'
}
$null = New-Item -ItemType Directory -Force -Path $WorkDirectory
$headers = @{ Authorization = "Bearer $Token"; 'X-WinanVM-Agent' = '1' }
$utf8 = New-Object System.Text.UTF8Encoding($false)
$utf8Bom = New-Object System.Text.UTF8Encoding($true)

function Read-CommandOutput([string]$Path) {
    $stream = [IO.File]::OpenRead($Path)
    try {
        $buffer = New-Object byte[] ([int][Math]::Min($stream.Length, 1MB))
        $offset = 0
        while ($offset -lt $buffer.Length) {
            $count = $stream.Read($buffer, $offset, $buffer.Length - $offset)
            if ($count -eq 0) { break }
            $offset += $count
        }
        $text = $utf8.GetString($buffer, 0, $offset)
        if ($stream.Length -gt $buffer.Length) { $text += "`r`n[Output truncated at 1 MiB]" }
        return $text
    } finally {
        $stream.Dispose()
    }
}

$lock = $null
try {
    $lock = [IO.File]::Open((Join-Path $WorkDirectory 'agent.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
    [IO.File]::WriteAllText((Join-Path $WorkDirectory 'agent.pid'), "$PID", $utf8)
    while (-not (Test-Path -LiteralPath (Join-Path $WorkDirectory 'stop'))) {
        try {
            $task = Invoke-RestMethod -UseBasicParsing -Uri "$ServerUrl/next" -Headers $headers -TimeoutSec 10
            if (-not $task.id) {
                Start-Sleep -Seconds 2
                continue
            }
            if ($task.id -notmatch '^[a-f0-9]{32}$' -or $task.shell -notin @('cmd','powershell') -or
                [int]$task.timeout_seconds -lt 1 -or [int]$task.timeout_seconds -gt 600) {
                throw 'Invalid task.'
            }
            $prefix = Join-Path $WorkDirectory $task.id
            $resultPath = "$prefix.json"
            if (-not (Test-Path -LiteralPath $resultPath)) {
                $result = @{ id = $task.id; exit_code = -1; stdout = ''; stderr = ''; timed_out = $false }
                if (Test-Path -LiteralPath "$prefix.running") {
                    $result.stderr = 'Previous execution was interrupted; command was not executed again.'
                } else {
                    [IO.File]::WriteAllText("$prefix.running", (Get-Date).ToString('o'), $utf8)
                    try {
                        if ($task.shell -eq 'cmd') {
                            $executable = "$env:SystemRoot\System32\cmd.exe"
                            $scriptPath = "$prefix.cmd"
                            [IO.File]::WriteAllText($scriptPath, "@chcp 65001 >nul`r`n$($task.command)`r`n", $utf8)
                            $arguments = "/d /c `"`"$scriptPath`"`""
                        } else {
                            $executable = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
                            $scriptPath = "$prefix.ps1"
                            $prelude = '[Console]::OutputEncoding = New-Object Text.UTF8Encoding($false); $OutputEncoding = [Console]::OutputEncoding'
                            [IO.File]::WriteAllText($scriptPath, "$prelude`r`n$($task.command)`r`n", $utf8Bom)
                            $arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$scriptPath`""
                        }
                        $process = Start-Process -FilePath $executable -ArgumentList $arguments -WorkingDirectory $WorkDirectory `
                            -WindowStyle Hidden -RedirectStandardOutput "$prefix.out" -RedirectStandardError "$prefix.err" -PassThru
                        $null = $process.Handle
                        if (-not $process.WaitForExit([int]$task.timeout_seconds * 1000)) {
                            $result.timed_out = $true
                            & "$env:SystemRoot\System32\taskkill.exe" /PID $process.Id /T /F | Out-Null
                            $null = $process.WaitForExit(5000)
                        }
                        $process.Refresh()
                        $result.exit_code = $process.ExitCode
                        $result.stdout = Read-CommandOutput "$prefix.out"
                        $result.stderr = Read-CommandOutput "$prefix.err"
                        $process.Dispose()
                    } catch {
                        $result.stderr = $_.ToString()
                    }
                }
                $result.finished_at = (Get-Date).ToUniversalTime().ToString('o')
                [IO.File]::WriteAllText("$resultPath.tmp", ($result | ConvertTo-Json -Compress), $utf8)
                Move-Item -LiteralPath "$resultPath.tmp" -Destination $resultPath
            }
            $null = Invoke-RestMethod -UseBasicParsing -Uri "$ServerUrl/result" -Headers $headers `
                -Method Post -ContentType 'application/json; charset=utf-8' -InFile $resultPath -TimeoutSec 30
        } catch {
            [IO.File]::WriteAllText((Join-Path $WorkDirectory 'last-error.txt'), $_.ToString(), $utf8)
            Start-Sleep -Seconds 3
        }
    }
} finally {
    if ($null -ne $lock) {
        Remove-Item -LiteralPath (Join-Path $WorkDirectory 'agent.pid') -ErrorAction SilentlyContinue
        $lock.Dispose()
    }
}
