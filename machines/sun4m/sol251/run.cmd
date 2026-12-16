@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Solaris 2.5.1 on a SPARCstation 20 (sun4m): 512 MB RAM, CG14 screen at 1280x1024. See run.sh.
rem The terminal holds ttya and the QEMU monitor: Ctrl-A c switches, Ctrl-A x quits.
bin\windows-%arch%\qemu-system-sparc.exe ^
 -name "Solaris 2.5.1 SPARC SS-20" ^
 -M SS-20 -bios ss20-obp-2.25.bin -m 512 ^
 -vga cg14 -serial mon:stdio ^
 -drive file=nvram.bin,if=none,id=nvram,format=raw -global sysbus-m48t08.drive=nvram ^
 -drive file=sol251.qcow2,if=scsi,bus=0,unit=3,format=qcow2 ^
 -nic user,model=lance,hostname=sol251,hostfwd=tcp:127.0.0.1:42513-:23 ^
 %*
