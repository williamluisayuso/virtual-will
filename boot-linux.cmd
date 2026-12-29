@echo off
rem Boots Linux from the permanent disk if there is one, otherwise the live system.
rem   boot-linux                normal start
rem   boot-linux live           the live system, which forgets everything
rem   boot-linux --memory 1G    extra options are passed on
setlocal
set "R=%~dp0"
set "ARGS=%*"
set "DISK=%R%images\linux-disk.img"
set "MEM=--memory 512M"
echo "%ARGS%" | findstr /C:"--memory" >nul && set "MEM="
if /i "%~1"=="live" (
  set "ARGS=%2 %3 %4 %5 %6 %7 %8 %9"
  goto live
)
if not exist "%DISK%" goto live
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%DISK%" --cmdline "console=ttyS0,115200 modules=virtio_blk,ext4 root=/dev/vda rootfstype=ext4 quiet" %MEM% %ARGS%
exit /b %errorlevel%
:live
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%R%images\alpine-virt-3.25.1-x86_64.iso" --read-only --cmdline "console=ttyS0,115200 modules=loop,squashfs,virtio_blk quiet" %MEM% %ARGS%
exit /b %errorlevel%
