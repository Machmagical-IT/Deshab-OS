@echo off
setlocal enabledelayedexpansion

set "SCRIPT_DIR=%~dp0"

REM ===== Existing-image selection menu =====
REM Repo build configs define 4 variants: dev, release, realtest, ne.
REM Only images that actually exist as ISO\deshab-<variant>.img are listed.
REM Priority: argument > QEMU_VARIANT env > interactive prompt.
REM Numeric input selects the index shown in the current existing-image menu.
REM Usage: run_qemu.bat [1..N | dev | release | realtest | ne]

set "COUNT=0"
for %%V in (dev release realtest ne) do (
    if exist "%SCRIPT_DIR%deshab-%%V.img" (
        set /a COUNT+=1
        set "MENU_!COUNT!=%%V"
    )
)

if "!COUNT!"=="0" (
    echo [qemu] No images found in %SCRIPT_DIR% ^(expected deshab-dev.img, deshab-release.img, deshab-realtest.img, deshab-ne.img^).
    echo [qemu] Build one first: build.bat -Variant release ^(or build.bat -Variant both for dev + release^).
    pause
    exit /b 1
)

set "INPUT=%~1"
if not defined INPUT if defined QEMU_VARIANT set "INPUT=%QEMU_VARIANT%"
set "INTERACTIVE=0"
if not defined INPUT set "INTERACTIVE=1"

:menu_prompt
if "!INTERACTIVE!"=="1" (
    echo.
    echo [qemu] Select an existing image in %SCRIPT_DIR% ^(!COUNT! found^):
    for /l %%I in (1,1,!COUNT!) do (
        echo   %%I. !MENU_%%I!  ^(deshab-!MENU_%%I!.img^)
    )
    set "CHOICE="
    set /p "CHOICE=Choice [1-!COUNT!, or variant name, Enter=1]: "
    if not defined CHOICE set "CHOICE=1"
    set "INPUT=!CHOICE!"
)

:resolve_choice
set "SEL_VARIANT="
for /l %%I in (1,1,!COUNT!) do (
    if "!INPUT!"=="%%I" set "SEL_VARIANT=!MENU_%%I!"
    if /i "!INPUT!"=="!MENU_%%I!" set "SEL_VARIANT=!MENU_%%I!"
)
if not defined SEL_VARIANT (
    if "!INTERACTIVE!"=="1" (
        echo [qemu] Invalid choice: !INPUT!. Enter 1-!COUNT! or a listed variant name.
        goto :menu_prompt
    )
    echo [qemu] Unknown choice or image missing: !INPUT! ^(only existing images listed are selectable^).
    pause
    exit /b 1
)

set "VARIANT=!SEL_VARIANT!"
set "IMG=%SCRIPT_DIR%deshab-%VARIANT%.img"
if not exist "%IMG%" (
    echo [qemu] Image not found: %IMG%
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
