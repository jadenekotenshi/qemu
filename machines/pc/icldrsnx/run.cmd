@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "ICL DRS/NX V7L7 Pentium ISA PC" ^
 -M isapc -cpu pentium -m 32 ^
 -rtc base=1995-06-01 ^
 -drive file=icldrsnx.qcow2,if=none,id=hd0,format=qcow2 ^
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cmd-during-drq=on,cyls=1015,heads=16,secs=63 ^
 -device aha154x,id=aha ^
 -drive if=none,id=cd0,media=cdrom,readonly=on ^
 -device scsi-cd,drive=cd0,bus=aha.0,scsi-id=2 ^
 -vga none -device et4000 ^
 -no-fd-bootchk -boot order=c,menu=off ^
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:27023-:23 ^
 -device wd8003,netdev=n0,iobase=0x280,irq=3 ^
 -monitor stdio ^
 %*
