@echo off
cd /d "%~dp0"
rem Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem MacWorks XL 3.0 on a Macintosh XL (macxl): 68000, 1 MB RAM, 608x431 screen, 10 MB Widget. See run.sh.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "MacWorks XL 3.0 68000 MACINTOSH XL" ^
 -M macxl -m 1 ^
 -icount shift=11,align=on,sleep=on ^
 -global lisa-fdc.pram=pram.bin ^
 -drive file=widget.aif,if=ide,format=aaruformat ^
 -drive if=floppy ^
 -monitor stdio ^
 %*
