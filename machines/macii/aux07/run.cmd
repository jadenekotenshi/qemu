@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem A/UX 0.7 on a Macintosh IIx (macii): 68030 and 68882, 8 MB RAM, Macintosh II Video Card. See run.sh.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "A/UX 0.7 68030 Macintosh IIx" ^
 -M macii,video=toby -m 8 -kernel unix ^
 -drive file=pram.img,format=raw,if=mtd ^
 -drive file=aux07.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -monitor stdio ^
 %*
