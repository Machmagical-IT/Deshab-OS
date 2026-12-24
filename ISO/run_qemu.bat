@echo off
setlocal enabledelayedexpansion

set "SCRIPT_DIR=%~dp0"

REM ===== Variant selection: dev / release / realtest / ne =====
REM Priority: argument > QEMU_VARIANT env > interactive menu > first existing image
REM Usage: run_qemu.bat [dev|release|realtest|ne]
set "VARIANT="
if not "%~1"=="" set "VARIANT=%~1"
if not defined VARIANT if defined QEMU_VARIANT set "VARIANT=%QEMU_VARIANT%"
REM Menu/default only picks an existing image so a missing dev image does not close the window
set "S_DEV=missing"
if exist "%SCRIPT_DIR%deshab-dev.img" set "S_DEV=ok"
set "S_REL=missing"
if exist "%SCRIPT_DIR%deshab-release.img" set "S_REL=ok"
set "S_RT=missing"
if exist "%SCRIPT_DIR%deshab-realtest.img" set "S_RT=ok"
set "S_NE=missing"
if exist "%SCRIPT_DIR%deshab-ne.img" set "S_NE=ok"
REM No interactive prompt: double-clicking must not sit waiting for input.
REM Pass a variant as argument (run_qemu.bat release) to override; default = dev.
REM Picks the first existing of dev/release/ne/realtest.
if not defined VARIANT if exist "%SCRIPT_DIR%deshab-dev.img" set "VARIANT=dev"
if not defined VARIANT if exist "%SCRIPT_DIR%deshab-release.img" set "VARIANT=release"
if not defined VARIANT if exist "%SCRIPT_DIR%deshab-ne.img" set "VARIANT=ne"
if not defined VARIANT if exist "%SCRIPT_DIR%deshab-realtest.img" set "VARIANT=realtest"
if not defined VARIANT set "VARIANT=dev"
REM Validate variant name (also accepts passing 1/2/3/4 as argument)
if "%VARIANT%"=="1" set "VARIANT=dev"
if "%VARIANT%"=="2" set "VARIANT=release"
if "%VARIANT%"=="3" set "VARIANT=realtest"
if "%VARIANT%"=="4" set "VARIANT=ne"
if not "%VARIANT%"=="dev" if not "%VARIANT%"=="release" if not "%VARIANT%"=="realtest" if not "%VARIANT%"=="ne" (
    echo [qemu] Unknown variant: %VARIANT% ^(expected dev / release / realtest / ne^)
    pause
    exit /b 1
)

set "IMG=%SCRIPT_DIR%deshab-%VARIANT%.img"

if not exist "%IMG%" (
    echo [qemu] Image not found: %IMG%
    echo [qemu] Run ..\build.bat first -- default builds dev and release; use -Variant all for realtest/ne.
    echo [qemu] Or build selected only: build.bat -Variant %VARIANT%
    echo [qemu] Existing images can be selected by number at the menu.
    pause
    exit /b 1
)
echo [qemu] Variant: %VARIANT%
echo [qemu] Image: %IMG%
REM NE/release/realtest use vmm=0 + linux_guest=0, so nested VMX is not needed.
REM On hosts where WSLg windows are unreliable, use the native Windows window.
if not "%VARIANT%"=="dev" if exist "C:\Program Files\qemu\qemu-system-x86_64.exe" (
    echo [qemu] Using native Windows QEMU window ^(TCG; no nested VMX needed^).
    call "%SCRIPT_DIR%run_qemu_win.bat" %VARIANT%
    exit /b !ERRORLEVEL!
)
echo [qemu] Launcher: WSL KVM via run_qemu_kvm.sh

where wsl >nul 2>&1
if errorlevel 1 (
    echo [qemu] wsl was not found. run_qemu.bat boots through ISO\run_qemu_kvm.sh.
    pause
    exit /b 1
)

set "IMG_FWD=%IMG:\=/%"
set "SH_FWD=%SCRIPT_DIR:\=/%run_qemu_kvm.sh"
for /f "delims=" %%W in ('wsl wslpath -a "%IMG_FWD%"') do set "IMG_WSL=%%W"
for /f "delims=" %%W in ('wsl wslpath -a "%SH_FWD%"') do set "SH_WSL=%%W"
if not defined IMG_WSL (
    echo [qemu] wslpath failed for %IMG%
    pause
    exit /b 1
)
if not defined SH_WSL (
    echo [qemu] wslpath failed for run_qemu_kvm.sh
    pause
    exit /b 1
)

echo [qemu] WSL image: %IMG_WSL%
echo [qemu] Display: sdl
REM Do not kill WSL/WSLg (msrdc) on every run: doing so tears down the RDP
REM input/render session under the user and leaves the new QEMU window with
REM unresponsive mouse/keyboard.  run_qemu_kvm.sh handles stale QEMU instances
REM for this image itself.
REM Do not attach QEMU's -serial stdio to the console: the boot log volume can
REM block or be paused by Windows console QuickEdit, freezing the VM on the
REM splash screen.  Redirect serial to a file instead.
set "SERLOG=%SCRIPT_DIR%..\.build_tmp\qemu-serial.log"
set "QEMU_SERIAL_LOG=%SERLOG%"
if defined WSLENV (
    set "WSLENV=%WSLENV%:QEMU_SERIAL_LOG/p"
) else (
    set "WSLENV=QEMU_SERIAL_LOG/p"
)
REM Launch QEMU detached from this console. Keeping a cmd console attached
REM breaks WSLg/SDL input focus (mouse/keyboard land on the console window);
REM detaching also lets this launcher window close immediately.
powershell -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -Command "Start-Process -WindowStyle Hidden -FilePath 'wsl.exe' -ArgumentList @('bash','%SH_WSL%','%VARIANT%')"
if errorlevel 1 (
    echo [qemu] failed to start detached WSL launcher.
    pause
    exit /b 1
)
REM Bring the new WSLg QEMU window to the foreground/move it on-screen.
powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%show_qemu_window.ps1" -Wait 20
endlocal & exit /b 0
