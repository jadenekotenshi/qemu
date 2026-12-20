@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem HP-UX 7.0 on an HP 9000/370 (68030 and 68882), 32 MB RAM. See run.sh.
rem set GFX=none for a serial console in this window instead of the display.
if not defined GFX set GFX=98550
set display=
if /i "%GFX%"=="none" set display=-display none
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "HP-UX 7.0 68k HP9000/370" ^
 -M hp9k370,gfx=%GFX% -m 32 -L rom ^
 %display% -serial mon:stdio ^
 -drive file=hpux70.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0,vendor=HP,product=97548S ^
 -drive file=frame.qcow2,if=none,id=hd1,format=qcow2 ^
 -device scsi-hd,scsi-id=1,drive=hd1,vendor=HP,product=97548S ^
 -nic user,model=hp98643,hostfwd=tcp:127.0.0.1:7023-:23,hostfwd=tcp:127.0.0.1:7021-:21 ^
 %*
