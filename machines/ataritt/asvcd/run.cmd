@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Atari System V 1.1-06 on an Atari TT030 (ataritt) with a Crazy Dots II colour card
rem (2 MB, X at 1600 x 1200 in 256 colours): 68030, 68882, 10 MB ST-RAM, 256 MB TT-RAM. See run.sh.
rem telnet 127.0.0.1 2336, rsh port 2536. Log in as root, no password. Shut down with init 0.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "Atari System V 68030 ATARI TT Crazy Dots II" ^
 -M ataritt,nvram=asv.nvram,riebl-addr=0xe10000,vme-video=crazydots2,vme-video-mb=2 ^
 -m 256 -bios tos306us.img ^
 -icount shift=auto ^
 -display sdl -serial mon:stdio ^
 -drive file=asv.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,model=atari-riebl,hostfwd=tcp:127.0.0.1:2336-:23,hostfwd=tcp:127.0.0.1:2536-:514 ^
 %*
