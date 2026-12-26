@echo off
rem One command inside the Windows guest: fetch the matching VirtIO GPU 3D package from the
rem host, unpack it and install it. Picks the package by comparing the driver that is already
rem installed, so running this never downgrades a newer official build.
rem
rem   install_gpu3d_oneclick.cmd                  use the default server
rem   install_gpu3d_oneclick.cmd http://IP:8099   another server
rem   install_gpu3d_oneclick.cmd /force           install even if the current driver is newer
rem
rem Exit codes: 0 installed (or restart pending), 1 not administrator, 2 not ARM64,
rem 3 no package found, 4 mixed package, 5 package unknown, 6 bad signature,
rem 7 boot configuration backup failed, 8 pnputil failed, 9 download failed,
rem 10 refusing to downgrade a newer driver.
setlocal EnableExtensions EnableDelayedExpansion

if /i "%~1"=="/?" goto :usage
if /i "%~1"=="/help" goto :usage

if not "%GPU3D_BASE%"=="" set "BASE=%GPU3D_BASE%"
set "FORCE="
if "%BASE%"=="" (
    set "BASE=http://172.23.103.205:8099"
    if not "%~1"=="" if /i not "%~1"=="/force" set "BASE=%~1"
)
echo %*| findstr /i /c:"/force" >nul && set "FORCE=1"

set "WORK=%SystemDrive%\GpuDebug\oneclick"
set "ZIP=%WORK%\gpu3d.zip"

echo ============================================================
echo  VirtIO GPU 3D - one click
echo  Server: !BASE!
echo ============================================================

rem ---- gates -------------------------------------------------
fltmc >nul 2>&1
if errorlevel 1 (
    echo [X] Administrator rights are required.
    echo     Run this from the guest console, or right-click and pick "Run as administrator".
    exit /b 1
)
if /i not "%PROCESSOR_ARCHITECTURE%"=="ARM64" if /i not "%PROCESSOR_ARCHITEW6432%"=="ARM64" (
    echo [X] This driver runs on Windows ARM64 only.
    exit /b 2
)

rem ---- which package does this machine need? -----------------
set "CURRENT=%SystemRoot%\System32\drivers\viogpu3d.sys"
set "PKGNAME="
if not exist "%CURRENT%" (
    set "PKGNAME=gpu3d-v06.zip"
    echo [i] No viogpu3d driver installed yet: fresh install.
) else (
    call :sha256 "%CURRENT%"
    set "H=!R!"
    echo [i] Installed viogpu3d.sys SHA256 = !H!
    rem Official v0.6, built 2026-11-17.
    if /i "!H!"=="24824D4DF669987313F06C382E39DB2866F408C213B6CBCA916A2E01F342D31B" (
        set "PKGNAME=gpu3d-v06.zip"
        echo [i] Installed build: official v0.6 (2026-11-17) - reinstalling the same set.
    )
    rem Official arm64x-signed, built 2026-10-29.
    if not defined PKGNAME if /i "!H!"=="642F2D861124639059469722C165FB9A640EED0DAD97D30E59E5A42B88D4B1D6" (
        set "PKGNAME=gpu3d-arm64x.zip"
        echo [i] Installed build: official arm64x-signed (2026-10-29) - reinstalling the same set.
    )
    if not defined PKGNAME (
        echo [!] The installed driver is neither cached official build.
        if not defined FORCE (
            echo [X] Refusing to replace it: it is most likely a newer official package, and
            echo     installing one of these would be a downgrade.
            echo     Run with /force only if that is what you want.
            exit /b 10
        )
        set "PKGNAME=gpu3d-v06.zip"
        echo [!] Forced: installing official v0.6 over it.
    )
)
set "URL=!BASE!/!PKGNAME!"
echo [i] Package: !URL!

rem Whatever drives the display now, written down before it is replaced. A 2D or basic
rem display driver on the same virtio-gpu device is normal: viogpu3d takes that device over.
mkdir "!WORK!" >nul 2>&1
pnputil /enum-devices /class Display /drivers >"!WORK!\display-before.txt" 2>&1
echo [i] Current display devices: !WORK!\display-before.txt

rem ---- download ---------------------------------------------
mkdir "!WORK!" >nul 2>&1
del /q "!ZIP!" >nul 2>&1
echo [i] Downloading...
curl.exe -fsSL --retry 2 --max-time 120 -o "!ZIP!" "!URL!"
if not errorlevel 1 goto :have_zip
echo [!] curl.exe failed, trying PowerShell...
powershell -NoProfile -Command "try { Invoke-WebRequest -UseBasicParsing -Uri '!URL!' -OutFile '!ZIP!' } catch { exit 1 }" >nul 2>&1
if not errorlevel 1 goto :have_zip
echo [!] PowerShell failed, trying certutil...
certutil -urlcache -f "!URL!" "!ZIP!" >nul 2>&1
if errorlevel 1 goto :download_failed

:have_zip
for %%Z in ("!ZIP!") do set "ZSIZE=%%~zZ"
if not defined ZSIZE goto :download_failed
if !ZSIZE! LSS 1000000 goto :download_failed
echo [i] Downloaded !ZSIZE! bytes.

rem ---- unpack -----------------------------------------------
rmdir /s /q "!WORK!\drivers" >nul 2>&1
del /q "!WORK!\install_gpu3d.cmd" >nul 2>&1
tar -xf "!ZIP!" -C "!WORK!" >nul 2>&1
if not exist "!WORK!\install_gpu3d.cmd" (
    echo [!] tar could not unpack it, trying Expand-Archive...
    powershell -NoProfile -Command "try { Expand-Archive -LiteralPath '!ZIP!' -DestinationPath '!WORK!' -Force } catch { exit 1 }" >nul 2>&1
)
if not exist "!WORK!\install_gpu3d.cmd" (
    echo [X] Could not unpack !ZIP!
    exit /b 9
)

rem ---- install ----------------------------------------------
echo.
echo [i] Running the installer...
call "!WORK!\install_gpu3d.cmd" "!WORK!\drivers\viogpu3d"
set "RC=!errorlevel!"
echo.
if "!RC!"=="0" (
    echo [OK] Done. Restart Windows when ready.
) else if "!RC!"=="3010" (
    echo [OK] Done; Windows asks for a restart to finish.
) else (
    echo [X] Installer failed with exit code !RC!.
    echo     Log and backup: !WORK! and %SystemDrive%\GpuDebug
)
exit /b !RC!

:download_failed
echo [X] Could not download !URL!
echo     Check that this guest can reach the host: curl.exe -v !URL!
exit /b 9

rem ---- helpers ----------------------------------------------
:sha256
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
echo Usage: install_gpu3d_oneclick.cmd [server-url] [/force]
echo   Downloads the matching VirtIO GPU 3D package, unpacks it and installs it.
echo   server-url  default http://172.23.103.205:8099 (or set GPU3D_BASE)
echo   /force      install even when the driver already present is neither known build
exit /b 0
