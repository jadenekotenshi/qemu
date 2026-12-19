@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Arthur 1.20 on an Acorn Archimedes 420: ARM2, 2 MB RAM, an 800 KB floppy drive, a 20 MB ST506 hard disc. See run.sh.
bin\windows-%arch%\qemu-system-arm.exe ^
 -name "Arthur 1.20 ARM2 A420" ^
 -M a420 -m 2M -bios arthur120.rom ^
 -icount shift=7,align=on,sleep=on ^
 -drive file=cmos.bin,format=raw,if=mtd ^
 -drive file=hd.qcow2,format=qcow2,if=ide,index=0 ^
 -nic none ^
 -monitor stdio ^
 %*
