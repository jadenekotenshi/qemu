@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Solaris 7 (11/99) on an Ultra 5 (sun4u): 512 MB RAM, Rage Pro screen at 1280x1024. See run.sh.
rem The terminal holds ttya and the QEMU monitor: Ctrl-A c switches, Ctrl-A x quits.
bin\windows-%arch%\qemu-system-sparc64.exe ^
 -name "Solaris 7 SPARC ULTRA5" ^
 -M sun4u,sun-keyboard=on -vga ati -prom-env output-device=screen:r1280x1024x76 ^
 -serial mon:stdio ^
 -m 512 ^
 -drive file=sol7.qcow2,if=none,id=hd,format=qcow2 ^
 -device ide-hd,drive=hd,bus=ide.0,unit=0 ^
 -nic user,model=sunhme,hostname=sol7,hostfwd=tcp:127.0.0.1:40723-:23 ^
 -boot c ^
 %*
