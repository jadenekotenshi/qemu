@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem NeXTSTEP 3.3 Pentium PC: see run.sh and README.txt.
rem set ISO=C:\path\file.iso and set FLOPPY=C:\path\file.img before run.cmd fill the drives.
set cdfile=
set fdfile=
if not "%ISO%"=="" set cdfile=,format=raw,file="%ISO%"
if not "%FLOPPY%"=="" set fdfile=,format=raw,file="%FLOPPY%"
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "NeXTSTEP 3.3 Pentium PC" ^
 -M pc,usb=off -cpu pentium -m 128 ^
 -global i8042.mouse-throttle=on -global isa-i8259.cascade-drop=on ^
 -global isa-i8259-pic.edge-irqs=0xc00 ^
 -vga none -device et4000 ^
 -boot order=ac,menu=off ^
 -device aha154x,id=scsi0,romfile=fw/aha1540b320_330.bin ^
 -drive file=ns33.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,bus=scsi0.0,scsi-id=0,drive=hd0 ^
 -drive if=none,id=cd0,media=cdrom,readonly=on%cdfile% ^
 -device scsi-cd,bus=scsi0.0,scsi-id=6,drive=cd0 ^
 -drive if=floppy,index=0,id=fd0%fdfile% ^
 -device am79c965,netdev=n0 ^
 -device sb16,dma16=7 ^
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:33486-:23 ^
 -object filter-next,id=next0,netdev=n0 ^
 -monitor stdio ^
 %*
