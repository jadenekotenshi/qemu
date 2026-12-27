@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem NCR UNIX 3.01 on an NCR Tower 1632 (68010), 4 MB RAM. See run.sh.
rem The console is this window; Ctrl-A C switches to the QEMU monitor.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "NCR UNIX 3.01 Tower 1632" ^
 -M tower1632 -m 4 ^
 -drive file=ncrunix301.qcow2,format=qcow2,if=ide ^
 -drive if=floppy ^
 -display none -serial mon:stdio ^
 %*
