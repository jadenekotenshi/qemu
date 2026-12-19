@echo off
cd /d "%~dp0"
rem Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem UniPlus+ UNIX System V 1.4 on a Lisa 2/10 (lisa210): 68000, 1 MB RAM, 720x364 screen, 10 MB Widget. See run.sh.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "UniPlus 1.4 68000 LISA 2/10" ^
 -M lisa210 -m 1 ^
 -icount shift=11,align=on,sleep=on ^
 -global lisa-fdc.pram=pram.bin ^
 -drive file=widget.aif,if=ide,format=aaruformat ^
 -global lisa-profile.tags-first=on ^
 -drive if=floppy ^
 -serial null -serial vc ^
 -monitor stdio ^
 %*
