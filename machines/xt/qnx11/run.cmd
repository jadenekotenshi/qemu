@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem QNX 1.1 on an IBM PC: see run.sh and README.txt.
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "QNX 1.1 demo 8088 IBM PC" ^
 -M isapc,fd-bootchk=off -cpu 486 -m 1 ^
 -global isa-pcspk.xt-switches=0x6d ^
 -vga std -global isa-vga.cga-crtc=on ^
 -drive file=qnx11.img,if=floppy,index=0,id=fd0,format=raw ^
 -drive if=floppy,index=1,id=fd1 ^
 -global isa-fdc.fallback=120 -global isa-fdc.fixed-rate=on ^
 -boot order=a,menu=off ^
 -serial none ^
 -nic none ^
 -monitor stdio ^
 %*
