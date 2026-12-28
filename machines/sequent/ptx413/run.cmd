@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "DYNIX/ptx V4.1.3 i486 Sequent Symmetry" ^
 -M sequent-symmetry -smp 4 -m 128 ^
 -drive if=scsi,bus=0,unit=0,format=qcow2,file=dynixptx.qcow2 ^
 -drive if=none,id=t0 -device scsi-tape,scsi-id=6,drive=t0 ^
 -nic user,hostfwd=tcp:127.0.0.1:23413-:23,hostfwd=udp:127.0.0.1:23413-:177 ^
 -display sdl -chardev vc,id=console,cols=80,rows=25,ctrl-h=on ^
 -serial chardev:console ^
 -monitor stdio ^
 %*
