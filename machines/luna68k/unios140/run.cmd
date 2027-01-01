@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem UniOS-U 1.40 on an OMRON LUNA-68K (68030), 16 MB RAM. See README.txt and run.sh.
rem This window is the QEMU monitor.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "UniOS-U 1.40 68030 LUNA-68K" ^
 -M luna68k,nvram=nvram.bin -m 16 -L roms ^
 -drive if=scsi,bus=0,unit=6,file=unios140.qcow2,format=qcow2 ^
 -nic user,model=lance,net=200.10.10.0/24,host=200.10.10.1,hostfwd=tcp:127.0.0.1:2368-200.10.10.2:23,hostfwd=tcp:127.0.0.1:2370-200.10.10.2:514 ^
 -serial null -serial null -serial null ^
 -monitor stdio ^
 %*
