@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem NEWS-OS 3.2 (December 1988) on a Sony NEWS PWS-1560 workstation. See README.txt and run.sh.
rem set SERIAL=1 before run.cmd: no window, a login here. Else this window holds the QEMU monitor.
rem set FD=file.img before run.cmd: a 1.44 MB floppy.
rem the time of 28 years ago
set now=1998-01-01T00:00:00
for /f %%t in ('powershell -NoProfile -Command "Get-Date (Get-Date).ToUniversalTime().AddYears(-28) -Format s"') do set now=%%t
set console=-monitor stdio
set scon=
if defined SERIAL set console=-serial stdio -display none -monitor none
if defined SERIAL set scon=,serial-console=on
set floppy=
if defined FD set floppy=-drive "file=%FD%,format=raw,if=floppy"
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "NEWS-OS 3.2 68030 PWS-1560" ^
 -M nws1580,model=pws1560,autoboot=on%scon% -L rom ^
 -rtc base=%now% ^
 -drive file=newsos32.qcow2,format=qcow2,if=none,id=hd ^
 -device scsi-hd,drive=hd,scsi-id=0,vendor=CDC,product=94171-9,ver=5950 ^
 -nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:33123-192.168.1.245:23,hostfwd=tcp:127.0.0.1:33114-192.168.1.245:514 ^
 %floppy% %console% ^
 %*
