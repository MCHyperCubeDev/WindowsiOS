@echo off
setlocal
fltmc >nul 2>&1
if errorlevel 1 (
    echo Run this file from an Administrator CMD inside the Windows ARM64 guest.
    exit /b 1
)
if not exist "%~dp0windowsios-suspend-arm64.exe" exit /b 2
set "target=%ProgramData%\WindowsiOS"
if not exist "%target%" mkdir "%target%"
if errorlevel 1 exit /b 3
schtasks /end /tn WindowsiOSSuspend >nul 2>&1
if exist "%target%\windowsios-suspend-arm64.exe" (
    "%target%\windowsios-suspend-arm64.exe" --recover
    if errorlevel 1 exit /b 4
)
copy /y "%~dp0windowsios-suspend-arm64.exe" "%target%\windowsios-suspend-arm64.exe" >nul
if errorlevel 1 exit /b 5
schtasks /create /tn WindowsiOSSuspend /sc ONSTART /ru SYSTEM /tr "\"%target%\windowsios-suspend-arm64.exe\"" /f
if errorlevel 1 exit /b 6
schtasks /run /tn WindowsiOSSuspend
if errorlevel 1 exit /b 7
echo Suspend helper installed. VirtIO Serial Driver and AndroidTools port are required.
exit /b 0
