@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem A/UX 3.1.1 on a Quadra 800 (q800): 68040, 128 MB RAM, 1152x870 screen with 256 colours. See run.sh.
rem Screen and its PRAM: run-portrait.cmd sets them for the Apple Portrait Display.
if not defined AUX_SCREEN set AUX_SCREEN=1152x870x8
if not defined AUX_PRAM set AUX_PRAM=pram.img
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "A/UX 3.1.1 68040 Quadra 800" ^
 -M q800 -m 128 -bios Quadra800.rom ^
 -g %AUX_SCREEN% ^
 -drive file=%AUX_PRAM%,format=raw,if=mtd ^
 -drive file=aux311.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -nic user,model=dp83932,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:31123-192.168.1.2:23,hostfwd=tcp:127.0.0.1:31514-192.168.1.2:514 ^
 -monitor stdio ^
 %*
