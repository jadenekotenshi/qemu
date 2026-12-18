@echo off
cd /d "%~dp0"
rem Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Lisa Workshop 2.0 with BASIC-Plus on a Lisa 2/5 (lisa2): 68000, 1 MB RAM, 720x364 screen, 5 MB ProFile. See run.sh.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "Lisa Workshop 2.0 BASIC 68000 LISA 2/5" ^
 -M lisa2 -m 1 ^
 -icount shift=11,align=on,sleep=on ^
 -global lisa-fdc.pram=pram.bin ^
 -drive file=profile.aif,if=ide,format=aaruformat ^
 -drive if=floppy ^
 -monitor stdio ^
 %*
