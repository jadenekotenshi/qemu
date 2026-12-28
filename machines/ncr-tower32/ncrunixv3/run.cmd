@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem NCR UNIX System V.3 on an NCR Tower 32/200 (68020), 8 MB RAM. See run.sh.
rem The console is this window; Ctrl-A C switches to the QEMU monitor.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "NCR UNIX V.3 Tower 32/200" ^
 -M tower32 -m 8 ^
 -drive file=ncrunixv3.qcow2,format=qcow2,if=scsi ^
 -drive file=unixv3.tap,format=raw,if=none,id=tape,readonly=on ^
 -device scsi-tape,drive=tape,scsi-id=3 ^
 -display none -serial mon:stdio ^
 %*
