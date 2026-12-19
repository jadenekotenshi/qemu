@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem RISC OS 3.10 on an Acorn A5000: ARM3, 4 MB RAM, a 1.6 MB floppy drive, a 512 MB IDE hard disc. See run.sh.
bin\windows-%arch%\qemu-system-arm.exe ^
 -name "RISC OS 3.10 ARM3 A5000" ^
 -M a5000 -m 4M -bios riscos310.rom ^
 -icount shift=6,align=on,sleep=on ^
 -drive file=cmos.bin,format=raw,if=mtd ^
 -drive file=hd.qcow2,format=qcow2,if=ide,index=0 ^
 -nic user,model=ether3 ^
 -monitor stdio ^
 %*
