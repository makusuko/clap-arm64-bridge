@echo off
rem SPDX-License-Identifier: LGPL-3.0-or-later
rem clap-arm64-bridge Windows install: provision the per-user runtime
rem under %LOCALAPPDATA%\ClapARMBridge. Per-plug-in .clap wrappers are
rem installed later by cab-manager into %LOCALAPPDATA%\Programs\Common\CLAP.
setlocal
set "ROOT=%LOCALAPPDATA%\ClapARMBridge"
if not exist "%ROOT%" mkdir "%ROOT%"
xcopy /E /I /Y /Q "%~dp0runtime" "%ROOT%\runtime" >nul
if errorlevel 1 (
    echo ERROR: copying the runtime to %ROOT%\runtime failed.
    exit /b 1
)
echo clap-arm64-bridge runtime installed to %ROOT%\runtime
if not exist "%ROOT%\runtime\qemu-system-aarch64.exe" (
    echo.
    echo WARNING: qemu-system-aarch64.exe is not in the runtime yet.
    echo Copy a Windows qemu build -- qemu-system-aarch64.exe and its DLLs,
    echo e.g. from https://qemu.weilnetz.de/w64/ -- into the runtime\
    echo folder next to this script, then re-run install.bat.
    echo NOTE: the qemu build must support -object memory-backend-file,
    echo -device ivshmem-plain and -virtfs (9p); stock Windows builds may
    echo lack them -- see README-Windows.txt.
)
echo.
echo Next steps:
echo   1. "%~dp0cab-manager.bat" install ^<plugin-id^>
echo      (downloads from the Open MPC catalog into %%LOCALAPPDATA%%\Programs\Common\CLAP)
echo   2. Rescan the plug-in list in the DAW.
echo.
echo cab-manager needs Python 3 with the py launcher: https://www.python.org/downloads/
endlocal
