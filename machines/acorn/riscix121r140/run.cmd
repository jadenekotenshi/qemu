@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem RISC iX 1.21 on an Acorn R140: ARM2, 4 MB RAM, internal ST506 controller with two 64 MB discs, AKA25 Ethernet card. See run.sh.
bin\windows-%arch%\qemu-system-arm.exe ^
 -name "RISC iX 1.21 ARM2 R140" ^
 -M r140 -m 4M -bios riscos310.rom ^
 -icount shift=7,align=on,sleep=on ^
 -drive file=cmos.bin,format=raw,if=mtd ^
 -drive file=st0.qcow2,format=qcow2,if=ide,index=0 ^
 -drive file=st1.qcow2,format=qcow2,if=ide,index=1 ^
 -nic user,hostfwd=tcp:127.0.0.1:2323-:23 ^
 -monitor stdio ^
 %*
