@echo off
rem Installs the VirtIO GPU 3D (viogpu3d) ARM64 driver inside the Windows guest.
rem Same intent as scripts\install_guest_gpu.ps1, for hosts where PowerShell is not handy:
rem validate the package, back up the display driver and boot configuration, install, report.
rem
rem   install_gpu3d.cmd [package-directory] [/ys] [/nosig]
rem
rem     package-directory  folder holding viogpu3d.inf, or its parent (Driver\, drivers\viogpu3d\)
rem     /ys                continue even if the package matches neither known signed build
rem     /nosig             skip the Authenticode check
rem
rem Both official packages report DriverVer 100.6.101.58000, so the version number cannot
rem tell them apart - only the file hashes can. A mixed set (SYS from one build, user-mode
rem DLLs from the other) is refused here: it is what shows up later as Code 43 or
rem "RES_INFO: blob not created".
setlocal EnableExtensions EnableDelayedExpansion

rem ---- arguments ---------------------------------------------
rem Help first: anything later may consume "/?" before it is looked at.
if /i "%~1"=="/?" goto :usage
if /i "%~1"=="/help" goto :usage
if /i "%~1"=="-h" goto :usage

rem Switches are matched inside the raw argument string, the directory is taken as %1 so a
rem path with spaces stays one argument.
set "FORCE="
set "NOSIG="
echo %*| findstr /i /c:"/ys" >nul && set "FORCE=1"
echo %*| findstr /i /c:"/nosig" >nul && set "NOSIG=1"
set "PKG=%~1"
if /i "%PKG:~0,1%"=="/" set "PKG="
if not defined PKG set "PKG=%~dp0"

echo ============================================================
echo  VirtIO GPU 3D ARM64 driver installer
echo ============================================================

rem ---- gates -------------------------------------------------
fltmc >nul 2>&1
if errorlevel 1 (
    echo [X] Administrator rights are required.
    echo     Right-click this file, then "Run as administrator".
    exit /b 1
)
if /i not "%PROCESSOR_ARCHITECTURE%"=="ARM64" if /i not "%PROCESSOR_ARCHITEW6432%"=="ARM64" (
    echo [X] This driver runs on Windows ARM64 only. This machine reports "%PROCESSOR_ARCHITECTURE%".
    exit /b 2
)

rem ---- find the package --------------------------------------
set "INF="
for %%C in ("%PKG%\viogpu3d.inf" "%PKG%\Driver\viogpu3d.inf" "%PKG%\drivers\viogpu3d\viogpu3d.inf" "%PKG%\viogpu3d\viogpu3d.inf") do (
    if not defined INF if exist "%%~fC" set "INF=%%~fC"
)
if not defined INF (
    echo [X] viogpu3d.inf not found under: %PKG%
    echo     Copy the driver folder next to this script, or pass its path.
    exit /b 3
)
for %%D in ("%INF%") do set "DIR=%%~dpD"
echo [i] Package: !DIR!

for %%F in (viogpu3d.sys viogpu3d.cat) do (
    if not exist "!DIR!%%F" (
        echo [X] Missing !DIR!%%F
        exit /b 3
    )
)

rem ---- identify the build by hash ----------------------------
call :sha256 "!DIR!viogpu3d.sys"
set "SYSHASH=!R!"
call :sha256 "!DIR!viogpu3d.cat"
set "CATHASH=!R!"
echo     viogpu3d.sys SHA256 = !SYSHASH!
echo     viogpu3d.cat SHA256 = !CATHASH!

set "KNOWN="
rem Official v0.6, built 2026-11-17 (the build that dxgmms2 paging rejected before).
if /i "!SYSHASH!"=="24824D4DF669987313F06C382E39DB2866F408C213B6CBCA916A2E01F342D31B" (
    if /i "!CATHASH!"=="F939B90F49D7CD25B9170AFF31289829C9BB61DF11565A89058A7BBB644ECBC9" (
        set "KNOWN=official v0.6 (built 2026-11-17)"
    ) else (
        echo [X] MIXED PACKAGE: the SYS is official v0.6 but the catalog is not.
        echo     Do not install this set; take both files from the same download.
        exit /b 4
    )
)
rem Official arm64x-signed, built 2026-10-29: same DriverVer, different binaries.
if not defined KNOWN if /i "!SYSHASH!"=="642F2D861124639059469722C165FB9A640EED0DAD97D30E59E5A42B88D4B1D6" (
    if /i "!CATHASH!"=="A7A8F2B5AE8C323B5A8108A9793F3F6B4ECF2103F317C02038351FF3300380B9" (
        set "KNOWN=official arm64x-signed (built 2026-10-29)"
    ) else (
        echo [X] MIXED PACKAGE: the SYS is arm64x-signed but the catalog is not.
        echo     Do not install this set; take both files from the same download.
        exit /b 4
    )
)
if not defined KNOWN (
    echo [!] This package matches neither known signed build.
    if not defined FORCE (
        echo     If you know where it came from, re-run with /ys to install it anyway.
        exit /b 5
    )
    set "KNOWN=unverified package (forced)"
)
echo [i] Build: !KNOWN!

if not defined NOSIG (
    powershell -NoProfile -Command "if ((Get-AuthenticodeSignature -LiteralPath '%DIR%viogpu3d.sys').Status -ne 'Valid') { exit 1 }" >nul 2>&1
    if errorlevel 1 (
        echo [X] Driver signature is not valid. Installation cancelled.
        echo     A locally rebuilt SYS needs test-signing mode; the official builds do not.
        exit /b 6
    )
    echo [i] Signature: valid
)

rem ---- back up what is there now ----------------------------
for /f "delims=" %%T in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd-HHmmss" 2^>nul') do set "STAMP=%%T"
if not defined STAMP set "STAMP=manual"
set "BAK=%SystemDrive%\GpuDebug\install-!STAMP!"
mkdir "!BAK!" >nul 2>&1
echo [i] Backup and log: !BAK!

bcdedit /export "!BAK!\before.bcd" >"!BAK!\bcd.log" 2>&1
if errorlevel 1 (
    echo [X] Could not back up the boot configuration. Installation cancelled.
    exit /b 7
)
pnputil /enum-drivers >"!BAK!\drivers-before.txt" 2>&1
reg export "HKLM\SYSTEM\CurrentControlSet\Services\VioGpu3D" "!BAK!\VioGpu3D.reg" /y >>"!BAK!\reg.log" 2>&1
reg export "HKLM\SYSTEM\CurrentControlSet\Services\vgpusrv" "!BAK!\vgpusrv.reg" /y >>"!BAK!\reg.log" 2>&1

rem Export every display-class INF already in the DriverStore, so the old driver can come back.
set "EXPORTED=0"
for /f "tokens=3" %%N in ('reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}" /s /v InfPath 2^>nul ^| findstr /i "REG_SZ"') do (
    set "NAME=%%N"
    if /i "!NAME:~0,3!"=="oem" if /i "!NAME:~-4!"==".inf" (
        if not exist "!BAK!\!NAME!" (
            pnputil /export-driver "!NAME!" "!BAK!\!NAME!" >>"!BAK!\export.log" 2>&1
            if not errorlevel 1 set /a EXPORTED+=1
        )
    )
)
echo [i] Exported !EXPORTED! existing display driver package(s)

rem ---- install ---------------------------------------------
echo.
echo [i] Installing !INF!
pnputil /add-driver "!INF!" /install
set "RC=!errorlevel!"
pnputil /enum-devices /class Display /drivers >"!BAK!\display-after.txt" 2>&1

echo.
if "!RC!"=="0" (
    echo [OK] pnputil finished.
) else if "!RC!"=="3010" (
    echo [OK] pnputil finished; Windows asks for a restart to complete the install.
) else (
    echo [X] pnputil failed with exit code !RC!. Details: !BAK!
    echo     The previous driver was backed up under !BAK!.
    exit /b 8
)

echo [i] Check the display device above: expected status "Started", no Code 43.
echo [i] This script does not reboot and does not change signature enforcement.
echo [i] If Windows stops booting, use the existing GPU Recovery / Safe Mode entry,
echo     then reinstall the driver exported under !BAK!.
exit /b 0

rem ---- helpers ----------------------------------------------
:sha256
rem %1 = file. Sets R to the lowercase hex digest, or "?" when certutil fails.
set "R=?"
set "LINE="
for /f "skip=1 delims=" %%H in ('certutil -hashfile "%~1" SHA256 2^>nul ^| findstr /v /c:"CertUtil"') do (
    if not defined LINE set "LINE=%%H"
)
if defined LINE (
    set "LINE=!LINE: =!"
    set "R=!LINE!"
)
exit /b 0

:usage
echo Usage: install_gpu3d.cmd [package-directory] [/ys] [/nosig]
echo   package-directory  folder holding viogpu3d.inf (default: this script's folder)
echo   /ys                install even if the package matches neither known signed build
echo   /nosig             skip the Authenticode signature check
exit /b 0
