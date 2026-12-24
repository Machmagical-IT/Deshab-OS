@echo off
setlocal enabledelayedexpansion
REM DeshabOS installer runner (native Windows QEMU, double-click friendly).
REM
REM   [1] Installer boot : boots ISO\deshab-installer.iso. Every deshab-*.img
REM                        found in this folder is attached to the VM as a
REM                        READ-ONLY virtio-blk disk whose serial is the file
REM                        name, so the installer can list the images by name.
REM                        The installer repartitions and formats the target,
REM                        then copies and verifies each source partition's
REM                        files into ISO\deshab-target.img (created here if
REM                        missing). It does not dd the whole image. No network.
REM                        (No 9p/virtio-fs: this QEMU build has no fsdev.)
REM   [2] Target boot    : boots ISO\deshab-target.img (after a successful
REM                        install, this is the installed DeshabOS disk).
REM
REM Requires:
REM   - QEMU at C:\Program Files\qemu
REM   - ISO\deshab-installer.iso   (build: wsl bash INSTALL/build_installer.sh)
REM   - at least one deshab-*.img in this folder (build.ps1 -Variant release ...)

set "SCRIPT_DIR=%~dp0"
set "QEMU=C:\Program Files\qemu\qemu-system-x86_64.exe"
set "QIMG=C:\Program Files\qemu\qemu-img.exe"
set "CODE=C:\Program Files\qemu\share\edk2-x86_64-code.fd"
set "ISO=%SCRIPT_DIR%deshab-installer.iso"
set "TGT=%SCRIPT_DIR%deshab-target.img"

if not exist "%QEMU%" (
    echo [installer] QEMU not found: %QEMU%
    pause
    exit /b 1
)
if not exist "%CODE%" (
    echo [installer] UEFI firmware not found: %CODE%
    pause
    exit /b 1
)

set "MODE=%~1"
if not defined MODE (
    echo [installer] Select boot mode:
    echo   1. Installer ISO   (copy deshab-*.img from this folder into the virtual disk^)
    echo   2. Target disk     (boot deshab-target.img^)
    set /p MODE="Choice [1-2, Enter=1]: "
)
if not defined MODE set "MODE=1"

if "%MODE%"=="1" goto install
if "%MODE%"=="2" goto boottarget
echo [installer] Unknown mode: %MODE%  (expected 1 or 2)
pause
exit /b 1

:install
if not exist "%ISO%" (
    echo [installer] Installer ISO not found: %ISO%
    echo [installer] Build it first:  wsl bash INSTALL/build_installer.sh   ^(run from repo root^)
    pause
    exit /b 1
)

REM ---- attach every deshab-*.img in this folder as a read-only virtio-blk disk ----
set "NSRC=0"
set "SRCARGS="
for %%F in ("%SCRIPT_DIR%deshab-*.img") do (
    if /I not "%%~nxF"=="deshab-target.img" (
        set /a NSRC+=1
        set SRCARGS=!SRCARGS! -drive id=src!NSRC!,if=none,format=raw,readonly=on,file="%%~fF" -device virtio-blk-pci,drive=src!NSRC!,serial=%%~nxF
    )
)
if "%NSRC%"=="0" (
    echo [installer] No deshab-*.img found in %SCRIPT_DIR%
    echo [installer] Build a system image first:  powershell -File build.ps1 -Variant release
    pause
    exit /b 1
)
echo [installer] Attaching %NSRC% image file^(s^) as read-only virtio disks.

if not exist "%TGT%" (
    echo [installer] Creating 26GiB raw virtual target disk: %TGT%
    "%QIMG%" create -f raw "%TGT%" 26G
    if errorlevel 1 (
        echo [installer] qemu-img create failed
        pause
        exit /b 1
    )
)
echo [installer] Booting installer. In the installer: pick an image, pick the target
echo [installer] disk, type YES. The target is repartitioned/formatted, then files are copied and verified.
"%QEMU%" -accel tcg -machine q35 -cpu qemu64 -m 4G -smp 2 ^
    -display gtk,grab-on-hover=off ^
    -drive if=pflash,format=raw,readonly=on,file="%CODE%" ^
    -drive id=cd0,if=none,media=cdrom,readonly=on,file="%ISO%" ^
    -device ide-cd,drive=cd0,bus=ide.1,bootindex=1 ^
    -drive id=tgt0,if=none,format=raw,file="%TGT%" ^
    -device ide-hd,drive=tgt0,bus=ide.0,bootindex=2 ^
    %SRCARGS% ^
    -serial stdio
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo [installer] QEMU exited with code %RC%.
    pause
)
endlocal & exit /b %RC%

:boottarget
if not exist "%TGT%" (
    echo [installer] Target disk not found: %TGT%
    echo [installer] Run mode 1 first to install DeshabOS into it.
    pause
    exit /b 1
)
echo [installer] Booting installed virtual disk: %TGT%
"%QEMU%" -accel tcg -machine q35,vmport=on -cpu qemu64 -m 4G -smp 2 ^
    -display gtk,grab-on-hover=off ^
    -drive if=pflash,format=raw,readonly=on,file="%CODE%" ^
    -drive id=osdisk,if=none,format=raw,file="%TGT%" ^
    -device ide-hd,drive=osdisk,bus=ide.0,bootindex=1 ^
    -serial stdio
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo [installer] QEMU exited with code %RC%.
    pause
)
endlocal & exit /b %RC%
