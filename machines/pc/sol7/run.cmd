@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem the terminal holds ttya and the QEMU monitor: Ctrl-A c switches, Ctrl-A x quits
rem telnet localhost 44723 reaches the guest; the 82557 because Solaris's pcn hangs under load
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "Solaris 7 X86 PC" ^
 -M pc-i440fx-11.2 -m 1024 -rtc base=utc ^
 -vga cirrus ^
 -drive file=sol7.qcow2,if=none,id=hd,format=qcow2 ^
 -device ide-hd,drive=hd,bus=ide.0,unit=0 ^
 -drive if=none,id=cd,media=cdrom,readonly=on ^
 -device ide-cd,drive=cd,bus=ide.1,unit=0 ^
 -nic user,model=i82557b,hostname=sol7,hostfwd=tcp:127.0.0.1:44723-:23 ^
 -boot order=c,menu=off ^
 -serial mon:stdio ^
 %*
