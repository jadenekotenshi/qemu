@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem A 486 PC AT: see run.sh and README.txt.
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "INTERACTIVE UNIX 4.1 486 PC AT" ^
 -M isapc,fd-bootchk=off -cpu 486 -m 16 ^
 -rtc base=localtime ^
 -global i8042.kbd-reply-us=1000 ^
 -vga none -device et4000,vgamem_mb=2 -device laserview ^
 -drive file=isc41.qcow2,if=none,id=hd0,format=qcow2 ^
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cyls=1024,heads=16,secs=63,bios-chs-trans=none,cmd-during-drq=on,cmd-delay-us=1000 ^
 -drive if=floppy,index=0,id=fd0 -global isa-fdc.fallback=144 ^
 -boot order=c,menu=off ^
 -serial telnet:127.0.0.1:20412,server=on,wait=off ^
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:20413-:23 ^
 -device wd8003,netdev=n0 ^
 -monitor stdio ^
 %*
