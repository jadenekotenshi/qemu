@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem QNX 1.2 on an IBM PC XT: see run.sh and README.txt.
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "QNX 1.2 8088 IBM PC XT" ^
 -M isapc,fd-bootchk=off -cpu 486 -m 1 ^
 -global isa-pcspk.xt-switches=0x6d ^
 -vga std -global isa-vga.cga-crtc=on ^
 -option-rom fw/ibm-xebec-62x0822-1985.bin ^
 -drive file=qnx12.qcow2,if=none,id=hd0,format=qcow2 ^
 -device xt-hdc,drive0=hd0 ^
 -drive if=floppy,index=0,id=fd0 ^
 -drive if=floppy,index=1,id=fd1 ^
 -global isa-fdc.fallback=120 -global isa-fdc.fixed-rate=on ^
 -boot order=c,menu=off ^
 -global isa-serial.thre-kick=off ^
 -serial telnet:127.0.0.1:10112,server=on,wait=off ^
 -nic none ^
 -monitor stdio ^
 %*
