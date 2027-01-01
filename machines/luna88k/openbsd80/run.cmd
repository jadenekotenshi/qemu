@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem OpenBSD 8.0/luna88k on an OMRON LUNA-88K (MC88100), 64 MB RAM. See README.txt and run.sh.
rem This window is the QEMU monitor.
bin\windows-%arch%\qemu-system-m88k.exe ^
 -name "OpenBSD 8.0 88100 LUNA-88K" ^
 -M luna88k,planes=8 -m 64 -L roms ^
 -drive file=nvram.bin,format=raw,if=mtd ^
 -drive file=openbsd80.qcow2,format=qcow2,if=none,id=hd ^
 -device scsi-hd,drive=hd,scsi-id=6 ^
 -nic user,model=lance,hostfwd=tcp:127.0.0.1:2389-:22 ^
 -serial null -serial null ^
 -monitor stdio ^
 %*
