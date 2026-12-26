param(
    [DateTimeOffset]$DisconnectUtc = '2026-11-26T04:40:02Z',
    [ValidateRange(1, 15)][int]$Minutes = 3
)

$start = $DisconnectUtc.UtcDateTime.AddMinutes(-$Minutes)
$end = $DisconnectUtc.UtcDateTime.AddMinutes($Minutes)
$logs = @(
    @{ LogName = 'Microsoft-Windows-RemoteDesktopServices-RdpCoreTS/Operational' },
    @{ LogName = 'Microsoft-Windows-TerminalServices-LocalSessionManager/Operational' },
    @{ LogName = 'Microsoft-Windows-TerminalServices-RemoteConnectionManager/Operational' },
    @{ LogName = 'Microsoft-Windows-DxgKrnl/Operational' },
    @{ LogName = 'Microsoft-Windows-Dwm-Core/Operational' },
    @{ LogName = 'System'; Id = @(14, 41, 219, 1001, 10110, 10111, 4101, 6008, 7026, 7031, 7034) },
    @{ LogName = 'Application'; Id = @(1000, 1001, 1002) }
)

$timeline = foreach ($filter in $logs) {
    $filter.StartTime = $start
    $filter.EndTime = $end
    $records = @()
    $issues = @()
    try {
        $records = @(Get-WinEvent -FilterHashtable $filter -MaxEvents 50 -ErrorAction Stop)
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound,*') {
            $issues = @($_.Exception.Message)
        }
    }
    [pscustomobject]@{
        Log = $filter.LogName
        QueryErrors = $issues
        Events = @($records | Sort-Object TimeCreated | ForEach-Object {
            [pscustomobject]@{
                Utc = $_.TimeCreated.ToUniversalTime().ToString('o')
                Id = $_.Id
                Provider = $_.ProviderName
                RecordId = $_.RecordId
                Message = $_.Message
                Data = @($_.Properties | ForEach-Object Value)
            }
        })
    }
}

[pscustomobject]@{
    Computer = $env:COMPUTERNAME
    DisconnectUtc = $DisconnectUtc.UtcDateTime.ToString('o')
    MinutesEitherSide = $Minutes
    OS = Get-CimInstance Win32_OperatingSystem | Select-Object Version, BuildNumber, LastBootUpTime
    Display = @(Get-CimInstance Win32_VideoController |
        Select-Object Name, DriverVersion, PNPDeviceID, Status, ConfigManagerErrorCode)
    DisplayDrivers = @(Get-CimInstance Win32_PnPSignedDriver -Filter "DeviceClass='DISPLAY'" |
        Select-Object DeviceName, DeviceID, InfName, DriverProviderName, DriverVersion)
    VirtioServices = @(Get-CimInstance Win32_SystemDriver -Filter "Name='VioGpu3D' OR Name='VirtioGpu'" |
        Select-Object Name, State, PathName)
    Dwm = @(Get-Process -Name dwm -ErrorAction SilentlyContinue | Select-Object Id, SessionId, StartTime)
    Dumps = @(Microsoft.PowerShell.Management\Get-ChildItem -LiteralPath "$env:SystemRoot\LiveKernelReports" -Filter '*.dmp' -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.LastWriteTimeUtc -ge $start -and $_.LastWriteTimeUtc -le $end } |
        Select-Object Name, Length, LastWriteTimeUtc)
    Timeline = @($timeline)
} | ConvertTo-Json -Depth 7 -Compress
