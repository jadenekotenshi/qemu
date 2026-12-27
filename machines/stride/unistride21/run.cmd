@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem UniStride 2.1 on a Stride 440 (68010), 4 MB RAM. See run.sh.
rem The console is this window; Ctrl-A C switches to the QEMU monitor.
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "UniStride 2.1 Stride 440" ^
 -M stride -m 4 -bios stride440.rom ^
 -drive if=mtd,file=cmos.img,format=raw ^
 -drive if=ide,file=unistride21.qcow2,format=qcow2 ^
 -nic user,model=omninet,hostfwd=tcp:127.0.0.1:4423-:23 ^
 -display none -serial mon:stdio ^
 %*
