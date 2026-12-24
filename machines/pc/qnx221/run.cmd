@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "QNX 2.21 486 PC" ^
 -M pc -cpu 486 -m 16 ^
 -rtc base=localtime ^
 -vga none -device ibm8514 ^
 -drive file=qnx221.qcow2,if=none,id=hd0,format=qcow2 ^
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cyls=978,heads=4,secs=32 ^
 -drive if=floppy,index=0,id=fd0 -global isa-fdc.fallback=144 ^
 -boot order=c,menu=off ^
 -chardev msmouse,id=ms -serial chardev:ms ^
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:22123-:23 ^
 -device wd8003,netdev=n0,model=8003eb,irq=5 ^
 -monitor stdio ^
 %*
