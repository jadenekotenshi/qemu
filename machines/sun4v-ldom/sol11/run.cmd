@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem no screen: the console is this window. Ctrl-A c switches to the QEMU monitor, Ctrl-A x quits
rem ssh -p 41122 user@localhost reaches the guest
bin\windows-%arch%\qemu-system-sparc64.exe ^
 -name "Solaris 11.4 SPARC SUN4V-LDOM" ^
 -M sun4v-ldom,nvram=nvram.vars -cpu Sun-UltraSparc-T2 -smp 4 -m 4096 ^
 -drive file=sol11.qcow2,format=qcow2,if=none,id=vd0 -device sun4v-vdisk,drive=vd0 ^
 -netdev user,id=n0,hostname=sol11,hostfwd=tcp:127.0.0.1:41122-:22 -device sun4v-vnet,netdev=n0 ^
 -nographic ^
 %*
