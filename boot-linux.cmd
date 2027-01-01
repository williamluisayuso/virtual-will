@echo off
rem Boots Linux from the permanent disk if there is one, otherwise the live system.
rem   boot-linux                normal start, with internet access; a website on port
rem                             8080 in Linux opens at http://localhost:8080
rem   boot-linux offline        without a network card
rem   boot-linux desktop        a graphical desktop in its own window, with sound and 4 cores; create it once with
rem                             python tools\install_linux.py --desktop
rem   boot-linux live           the live system, which forgets everything (no internet)
rem   boot-linux --forward 8080:80    another port: Windows 8080 to Linux 80
rem   boot-linux --memory 1G    extra options are passed on, after any word above
setlocal
set "R=%~dp0"
set "DISK=%R%images\linux-disk.img"
set "NET=--net"
set "FWD=--forward 8080"
set "MEM=--memory 512M"
set "MODE="
set "CPU="
set "SCREEN="
set "TTY="
if /i "%~1"=="offline" set "NET=" & set "FWD=" & shift
if /i "%~1"=="desktop" set "MODE=desktop" & set "MEM=--memory 2G" & set "CPU=--cpus 4" & set "SCREEN=--display --sound" & set "TTY= console=tty0" & shift
if /i "%~1"=="offline" set "NET=" & set "FWD=" & shift
if /i "%~1"=="live" set "MODE=live" & shift
set "ARGS=%1 %2 %3 %4 %5 %6 %7 %8 %9"
echo "%ARGS%" | findstr /C:"--memory" >nul && set "MEM="
echo "%ARGS%" | findstr /C:"--forward" >nul && set "FWD="
echo "%ARGS%" | findstr /C:"--cpus" >nul && set "CPU="
if "%MODE%"=="live" goto live
if "%MODE%"=="desktop" set "DISK=%R%images\desktop-disk.img"
if not exist "%DISK%" if "%MODE%"=="desktop" goto nodesktop
if not exist "%DISK%" goto live
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%DISK%" --cmdline "console=ttyS0,115200 modules=virtio_blk,ext4 root=/dev/vda rootfstype=ext4 quiet%TTY%" %SCREEN% %NET% %FWD% %CPU% %MEM% %ARGS%
exit /b %errorlevel%
:nodesktop
echo There is no desktop yet. Create it once with:
echo   python "%R%tools\install_linux.py" --desktop
exit /b 1
:live
"%R%bin\virtual-will.exe" --kernel "%R%images\alpine\boot\vmlinuz-virt" --initrd "%R%images\alpine\boot\initramfs-virt" --disk "%R%images\alpine-virt-3.25.1-x86_64.iso" --read-only --cmdline "console=ttyS0,115200 modules=loop,squashfs,virtio_blk quiet" %MEM% %ARGS%
exit /b %errorlevel%
