@echo off
rem Boots Linux from the permanent disk if there is one, otherwise the live system.
rem   boot-linux                normal start, with internet access
rem   boot-linux offline        without a network card
rem   boot-linux live           the live system, which forgets everything (no internet)
rem   boot-linux --memory 1G    extra options are passed on, after any word above
setlocal
set "R=%~dp0"
set "DISK=%R%images\linux-disk.img"
set "NET=--net"
set "MEM=--memory 512M"
set "MODE="
if /i "%~1"=="offline" set "NET=" & shift
if /i "%~1"=="live" set "MODE=live" & shift
set "ARGS=%1 %2 %3 %4 %5 %6 %7 %8 %9"
echo "%ARGS%" | findstr /C:"--memory" >nul && set "MEM="
if "%MODE%"=="live" goto live
if not exist "%DISK%" goto live
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%DISK%" --cmdline "console=ttyS0,115200 modules=virtio_blk,ext4 root=/dev/vda rootfstype=ext4 quiet" %NET% %MEM% %ARGS%
exit /b %errorlevel%
:live
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%R%images\alpine-virt-3.25.1-x86_64.iso" --read-only --cmdline "console=ttyS0,115200 modules=loop,squashfs,virtio_blk quiet" %MEM% %ARGS%
exit /b %errorlevel%
