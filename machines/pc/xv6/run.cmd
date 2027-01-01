@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem xv6 for x86-64 on a PC: see run.sh and README.txt.
rem Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
bin\windows-%arch%\qemu-system-x86_64.exe ^
 -name "xv6 X86_64 PC" ^
 -M pc -m 512 -smp 2 ^
 -drive file=xv6.img,index=0,media=disk,format=raw ^
 -drive file=fs.img,index=1,media=disk,format=raw ^
 -vga std ^
 -nic none ^
 -serial mon:stdio ^
 %*
