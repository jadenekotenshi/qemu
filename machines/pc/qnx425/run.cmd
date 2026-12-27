@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "QNX 4.25 PENTIUM3 PC" ^
 -nodefaults -M pc,vmport=on -cpu pentium3 -m 256 ^
 -rtc base=localtime ^
 -vga vmware ^
 -global piix3-ide.bios-bus-master=on ^
 -drive file=qnx425.qcow2,if=none,id=hd0,format=qcow2 ^
 -device ide-hd,drive=hd0,bus=ide.0,unit=0 ^
 -drive if=none,id=cd0,media=cdrom,readonly=on ^
 -device ide-cd,drive=cd0,bus=ide.1,unit=0 ^
 -global pcnet.bios-bus-master=on ^
 -nic user,model=pcnet,hostfwd=tcp:127.0.0.1:22425-:23 ^
 -monitor stdio ^
 %*
