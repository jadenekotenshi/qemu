@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem RISC OS 2.00 on a BBC A3000: ARM2, 4 MB RAM, VIDC1a, one 800 KB floppy drive, ICS IDE card with a 500 MB disc. See run.sh.
bin\windows-%arch%\qemu-system-arm.exe ^
 -name "RISC OS 2.00 ARM2 A3000" ^
 -M a3000,ics-ide-rom=ics-ide.rom -m 4M -bios riscos200.rom ^
 -icount shift=7,align=on,sleep=on ^
 -drive file=cmos.bin,format=raw,if=mtd ^
 -drive file=hd.qcow2,format=qcow2,if=ide,index=0 ^
 -monitor stdio ^
 %*
