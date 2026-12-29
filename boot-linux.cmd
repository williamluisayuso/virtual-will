@echo off
rem Boots Alpine Linux. Extra options are passed on, for example: boot-linux --memory 1G
setlocal
set "R=%~dp0"
set "MEM=--memory 512M"
echo %* | findstr /C:"--memory" >nul && set "MEM="
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%R%images\alpine-virt-3.25.1-x86_64.iso" --read-only --cmdline "console=ttyS0,115200 modules=loop,squashfs,virtio_blk quiet" %MEM% %*
