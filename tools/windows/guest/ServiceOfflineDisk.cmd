@echo off
setlocal
wpeinit
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
  if exist "%%D:\DESHAB-SERVICE-TARGET.TAG" if exist "%%D:\Windows\System32\Config\SYSTEM" (
    call :service %%D
    goto :done
  )
)
echo TARGET_NOT_FOUND >COM1
:done
wpeutil shutdown
exit /b
:service
set "disk=%1:"
if not exist "%disk%\scratch" mkdir "%disk%\scratch"
dism /English /Image:%disk%\ /ScratchDir:%disk%\scratch /Add-Driver /Driver:X:\Deshab\viostor.inf >"%disk%\driver-service.log" 2>&1
set "rc=%errorlevel%"
echo DISM_EXIT=%rc% >"%disk%\service-result.txt"
echo DISM_EXIT=%rc% >COM1
exit /b
