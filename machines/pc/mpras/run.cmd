@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "NCR MP-RAS 3.02.05 Pentium III PC" ^
 -M pc-i440fx-11.2,x-south-bridge=piix4 -cpu pentium3 -m 256 ^
 -rtc base=localtime ^
 -vga std ^
 -global piix4-ide.bios-bus-master=on -global ide-hd.dma-busy=on ^
 -drive file=mpras.qcow2,if=ide,index=0,format=qcow2 ^
 -drive if=none,id=floppy0 -device floppy,unit=0,drive=floppy0,drive-type=144 ^
 -boot order=c,menu=off ^
 -serial mon:stdio ^
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:25323-192.168.1.115:23 ^
 -device e1000,netdev=n0,bios-bus-master=on ^
 %*
