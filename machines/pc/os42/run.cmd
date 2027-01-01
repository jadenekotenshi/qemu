@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem OPENSTEP 4.2 Pentium II PC: see run.sh and README.txt.
rem set ISO=C:\path\file.iso and set FLOPPY=C:\path\file.img before run.cmd fill the drives.
set cdfile=
set fdfile=
if not "%ISO%"=="" set cdfile=,format=raw,file="%ISO%"
if not "%FLOPPY%"=="" set fdfile=,format=raw,file="%FLOPPY%"
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "OPENSTEP 4.2 Pentium II PC" ^
 -M pc,usb=off -cpu pentium2 -m 512 ^
 -global i8042.mouse-throttle=on -global isa-i8259.cascade-drop=on ^
 -vga std ^
 -boot order=ac,menu=off ^
 -drive file=os42.qcow2,if=ide,index=0,media=disk,format=qcow2 ^
 -drive if=ide,index=1,id=cd0,media=cdrom,readonly=on%cdfile% ^
 -drive if=floppy,index=0,id=fd0%fdfile% ^
 -device i82557b,netdev=n0,chip-model=on ^
 -device sb16 ^
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:42486-:23 ^
 -object filter-next,id=next0,netdev=n0 ^
 -monitor stdio ^
 %*
