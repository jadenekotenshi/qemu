@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem RISC/os 4.52 on a MIPS RS2030 workstation (rs2030): R2000A, 16 MB RAM, 1280x1024 screen. See run.sh.
rem This window is the serial port tty1, with a login. Ctrl-A C switches to the QEMU monitor.
bin\windows-%arch%\qemu-system-mips64.exe ^
 -name "RISC/os 4.52 MIPS RS2030" ^
 -M rs2030,nvram=nvram.bin -m 16 -bios rs2030.bin -icount shift=6 ^
 -drive file=riscos452.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,model=lance,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:41623-192.168.1.250:23 ^
 -serial mon:stdio ^
 %*
