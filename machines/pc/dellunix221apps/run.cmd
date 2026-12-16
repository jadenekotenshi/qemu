@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "Dell UNIX SVR4 2.2.1 Pentium PC" ^
 -M pc-i440fx-11.1 -cpu pentium -m 64 ^
 -rtc base=localtime ^
 -vga none -device s3-trio64,vgamem_mb=4,romfile=fw/s3t64vp.bin ^
 -drive file=dellunix221.qcow2,if=none,id=hd0,format=qcow2 ^
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cyls=1015,heads=16,secs=63,bios-chs-trans=none ^
 -drive if=floppy,index=0,id=fd0 -global isa-fdc.fallback=144 ^
 -boot order=c,menu=off ^
 -chardev msmouse,id=ms -serial chardev:ms -serial null ^
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:22221-:23 ^
 -device pcnet,netdev=n0 ^
 -monitor stdio ^
 %*
