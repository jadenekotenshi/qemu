@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem IRIX 6.5.22 on an SGI Indy (IP24): R5000 180 MHz, 256 MB RAM, 1280x1024 screen. See run.sh.
rem set CDISO=file.iso before run.cmd puts a CD in the drive (SCSI ID 4).
rem host-gl=on (3D on the graphics card) is for macOS and Linux only.
rem This window holds the QEMU monitor.
set cdimg=
if defined CDISO set "cdimg=,format=raw,file=%CDISO%"
bin\windows-%arch%\qemu-system-mips64.exe ^
 -name "IRIX 6.5 MIPS INDY" ^
 -M indy,nvram=nvram.bin -cpu R5000 -bios ip24prom.bin -m 256 ^
 -drive file=irix65.qcow2,format=qcow2,if=scsi,unit=1 ^
 -drive "if=scsi,unit=4,media=cdrom,readonly=on%cdimg%" ^
 -nic user,net=192.168.0.0/24,host=192.168.0.1,dns=192.168.0.3,hostfwd=tcp:127.0.0.1:45365-192.168.0.15:23,hostfwd=tcp:127.0.0.1:45366-192.168.0.15:514 ^
 -monitor stdio ^
 %*
