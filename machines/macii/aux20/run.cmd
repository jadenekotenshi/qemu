@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem A/UX 2.0 on a Macintosh IIx (macii): 68030 and 68882, 32 MB RAM, Apple 8*24 card. See run.sh.
rem Network: NuBus Ethernet card on QEMU's NAT, A/UX 10.0.2.15, telnet port 32123.
rem Screen: AUX_MONITOR=3 (default) 1152x870 B&W, 0 1152x870 colour, 6 640x480 colour.
if not defined AUX_MONITOR set AUX_MONITOR=3
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "A/UX 2.0 68030 Macintosh IIx" ^
 -M "macii,monitor=%AUX_MONITOR%,vrom=341-0868.bin" -m 32 -bios 97221136.rom ^
 -drive file=pram.img,format=raw,if=mtd ^
 -drive file=aux20.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -nic user,model=ae6,hostfwd=tcp:127.0.0.1:32123-:23 ^
 -serial telnet:127.0.0.1:32023,server=on,wait=off ^
 -monitor stdio ^
 %*
