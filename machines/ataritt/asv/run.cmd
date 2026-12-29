@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Atari System V 1.1-06 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM, 256 MB TT-RAM. See run.sh.
rem telnet 127.0.0.1 2337, rsh port 2537. Log in as root, no password. Shut down with init 0.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "Atari System V 68030 ATARI TT" ^
 -M ataritt,nvram=asv.nvram,riebl-addr=0xc10000 -m 256 -bios tos306us.img ^
 -icount shift=auto ^
 -serial mon:stdio ^
 -drive file=asv.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,model=atari-riebl,hostfwd=tcp:127.0.0.1:2337-:23,hostfwd=tcp:127.0.0.1:2537-:514 ^
 %*
