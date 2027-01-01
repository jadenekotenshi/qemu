@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem OPENSTEP 4.2 SPARC SS-20: see run.sh and README.txt.
rem set RES=1600x1280 before run.cmd gives another screen size; set ISO=C:\path\file.iso fills the CD drive.
if "%RES%"=="" set RES=1280x1024
set cdfile=
if not "%ISO%"=="" set cdfile=,format=raw,file="%ISO%"
bin\windows-%arch%\qemu-system-sparc.exe ^
 -name "OPENSTEP 4.2 SPARC SS-20" ^
 -M SS-20 -bios ss20-obp-2.25.bin -m 512 ^
 -global sysbus-esp.irq-latency-us=250 ^
 -vga cg14 -g %RES%x24 ^
 -drive file=nvram.bin,if=none,id=nvram,format=raw -global sysbus-m48t08.drive=nvram ^
 -drive file=os42.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=3,drive=hd0,vendor=SUN,product=SST31200N,removable=off ^
 -drive if=none,id=cd0,media=cdrom,readonly=on%cdfile% ^
 -device scsi-cd,scsi-id=6,drive=cd0 ^
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:42420-:23 ^
 -net nic,model=lance,netdev=n0 ^
 -object filter-next,id=next0,netdev=n0 ^
 -monitor stdio ^
 %*
