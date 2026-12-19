@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Professional MachTen 2.3 on Mac OS 7.5.3, Quadra 800 (q800): 68040, 128 MB RAM, 1152x870 screen with 256 colours. See run.sh.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "MachTen 2.3 68040 Quadra 800" ^
 -M q800,abs-mouse=on -m 128 -bios Quadra800.rom ^
 -g 1152x870x8 ^
 -drive file=pram.img,format=raw,if=mtd ^
 -drive file=machten23.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -nic user,model=dp83932,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:23023-192.168.1.23:23,hostfwd=tcp:127.0.0.1:23021-192.168.1.23:21 ^
 -monitor stdio ^
 %*
