@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem SunOS 4.0.2 on a Sun386i (sun386i): 386, 16 MB RAM, 1152x900 with 256 colours. See run.sh.
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "SunOS 4.0.2 i386 Sun386i" ^
 -M sun386i -m 16 -bios sun386i_v4.4_bootprom.bin ^
 -drive file=sunos402.qcow2,if=scsi,unit=2,format=qcow2 ^
 -drive file=nvram,if=mtd,format=raw ^
 -nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:38623-192.168.1.38:23 ^
 -monitor stdio ^
 %*
