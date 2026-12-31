@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem NEWS-OS 6.1.2 (1996) on a Sony NEWS NWS-4000 workstation. See README.txt and run.sh.
rem set SERIAL=1 before run.cmd: no window, a login here. Else this window holds the QEMU monitor.
rem set FD=file.img before run.cmd: a 1.44 MB floppy.
set console=-monitor stdio
set scon=
if defined SERIAL set console=-serial stdio -display none -monitor none
if defined SERIAL set scon=,serial-console=on
set floppy=
if defined FD set floppy=-drive "file=%FD%,format=raw,if=floppy"
bin\windows-%arch%\qemu-system-mips64.exe ^
 -name "NEWS-OS 6.1.2 MIPS NWS-4000" ^
 -M nws4000,autoboot=on,machine-id=0x11082d3a%scon% -L rom ^
 -drive file=newsos612.qcow2,format=qcow2,if=none,id=hd ^
 -device scsi-hd,drive=hd,scsi-id=0,vendor=SEAGATE,product=ST12550N,ver=0014 ^
 -nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:32863-192.168.1.247:23,hostfwd=tcp:127.0.0.1:32864-192.168.1.247:514 ^
 %floppy% %console% ^
 %*
