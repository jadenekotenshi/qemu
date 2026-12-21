@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem MacMinix 1.5.10.7 on Mac OS 7.5.3, Quadra 800 (q800): 68040, 8 MB RAM, 640x480 screen in 256 colours. See run.sh.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "MacMinix 1.5 68040 Quadra 800" ^
 -M q800,builtin-video=off,abs-mouse=on -m 8 -bios Quadra800.rom ^
 -device nubus-lemufb,width=640,height=480 ^
 -drive file=pram.img,format=raw,if=mtd ^
 -drive file=macminix.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -nic user,model=dp83932 ^
 -monitor stdio ^
 %*
