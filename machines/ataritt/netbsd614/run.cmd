@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem NetBSD/atari 6.1.4 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM, 64 MB TT-RAM. See run.sh.
rem telnet 127.0.0.1 2339, rsh port 2539. Log in as root, no password. Shut down with shutdown -h now.
rem set MONITOR=color for a colour monitor (640 x 400 console, no X11)
if not defined MONITOR set MONITOR=mono
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "NetBSD 6.1.4 68030 ATARI TT" ^
 -M ataritt,rtc-utc=on,monitor=%MONITOR% -m 64 -bios tos306us.img ^
 -serial mon:stdio ^
 -drive file=netbsd614.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,model=atari-ethernec,hostfwd=tcp:127.0.0.1:2339-:23,hostfwd=tcp:127.0.0.1:2539-:514 ^
 %*
