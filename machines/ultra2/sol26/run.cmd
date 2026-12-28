@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Solaris 2.6 on a Sun Ultra 2: 1 GB RAM, Creator3D at 1280x1024. See run.sh.
rem The terminal holds ttya and the QEMU monitor: Ctrl-A c switches, Ctrl-A x quits.
bin\windows-%arch%\qemu-system-sparc64.exe ^
 -name "Solaris 2.6 SPARC ULTRA2" ^
 -M ultra2,creator=on -serial mon:stdio ^
 -m 1024 ^
 -drive file=sol26.qcow2,if=scsi,bus=0,unit=0,format=qcow2 ^
 -nic user,hostname=sol26,hostfwd=tcp:127.0.0.1:42026-:23 ^
 %*
