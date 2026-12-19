@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem RISC iX 1.21 on an Acorn A540: ARM3, 8 MB RAM, AKA31 SCSI card with a 270 MB disc, AKA25 Ethernet card. See run.sh.
bin\windows-%arch%\qemu-system-arm.exe ^
 -name "RISC iX 1.21 ARM3 A540" ^
 -M a540,scsi-rom=aka31.rom -m 8M -bios riscos310.rom ^
 -icount shift=6,align=on,sleep=on ^
 -drive file=cmos.bin,format=raw,if=mtd ^
 -drive file=hd.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,hostfwd=tcp:127.0.0.1:2323-:23 ^
 -monitor stdio ^
 %*
