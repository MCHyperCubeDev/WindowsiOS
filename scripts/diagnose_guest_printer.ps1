[CmdletBinding()]
param(
    [string]$PrinterName = 'Brother DCP-T426W'
)

$ErrorActionPreference = 'Continue'

function Select-Properties {
    param(
        $InputObject,
        [string[]]$Names
    )

    if ($null -eq $InputObject) {
        return @()
    }

    @($InputObject | Select-Object $Names)
}

$os = Get-CimInstance Win32_OperatingSystem
$computer = Get-CimInstance Win32_ComputerSystem
$printers = @(Get-Printer -ErrorAction SilentlyContinue |
    Select-Object Name, DriverName, PortName, PrinterStatus, JobCount, Shared, Published)
$targetPrinter = @($printers | Where-Object Name -eq $PrinterName)
$printerPorts = @(Get-PrinterPort -ErrorAction SilentlyContinue |
    Where-Object {
        $_.Name -match '^(USB|WSD|IP_|PORTPROMPT:|LPT)' -or
        $_.Description -match 'USB|WSD|IPP|Standard TCP'
    } |
    Select-Object Name, Description, PrinterName, PortNumber, HostAddress)
$printerDrivers = @(Get-PrinterDriver -ErrorAction SilentlyContinue |
    Where-Object Name -match 'Brother|IPP|Universal|Generic|Text Only|Class Driver' |
    Select-Object Name, Manufacturer, DriverVersion, PrinterEnvironment)

$pnp = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
    Where-Object {
        $_.Class -eq 'Printer' -or
        $_.FriendlyName -match 'USB Printing Support|Brother DCP-T426W' -or
        $_.InstanceId -match '^(USBPRINT|USB)\\'
    } |
    Select-Object Status, Class, FriendlyName, InstanceId, Problem)

$spooler = Get-Service Spooler -ErrorAction SilentlyContinue |
    Select-Object Name, Status, StartType
$driverFiles = @(
    "$env:SystemRoot\System32\drivers\usbprint.sys",
    "$env:SystemRoot\System32\drivers\ipusb.sys",
    "$env:SystemRoot\System32\spool\drivers\arm64\3\usbmon.dll"
) | Select-Object -Unique | ForEach-Object {
    [pscustomobject]@{
        Path = $_
        Exists = Test-Path $_
        Version = if (Test-Path $_) { (Get-Item $_).VersionInfo.FileVersion } else { $null }
    }
}

[pscustomobject]@{
    Computer = [pscustomobject]@{
        Name = $env:COMPUTERNAME
        Architecture = $env:PROCESSOR_ARCHITECTURE
        Windows = "$($os.Caption) $($os.Version) build $($os.BuildNumber)"
        Manufacturer = $computer.Manufacturer
        Model = $computer.Model
    }
    TargetPrinter = $targetPrinter
    Printers = $printers
    PrinterPorts = $printerPorts
    CandidateDrivers = $printerDrivers
    PnpDevices = $pnp
    Spooler = $spooler
    DriverFiles = $driverFiles
} | ConvertTo-Json -Depth 8
