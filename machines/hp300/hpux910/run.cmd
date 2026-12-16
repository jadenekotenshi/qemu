@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem HP-UX 9.10 on an HP 9000/370 (68030 and 68882), 32 MB RAM. See run.sh.
rem set GFX=98544, 98543 or none for another console; set MACHINE=hp9k380 for a 68040.
if not defined GFX set GFX=98550
if not defined MACHINE set MACHINE=hp9k370
set display=
if /i "%GFX%"=="none" set display=-display none
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "HP-UX 9.10 68k HP9000" ^
 -M %MACHINE%,gfx=%GFX% -m 32 -L rom ^
 %display% -serial mon:stdio ^
 -drive file=hpux910.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -nic user,model=hp98643,hostfwd=tcp:127.0.0.1:9123-:23,hostfwd=tcp:127.0.0.1:9121-:21 ^
 %*
