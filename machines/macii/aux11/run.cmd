@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem A/UX 1.1 on a Macintosh IIx (macii): 68030 and 68882, 32 MB RAM, LEMU's video card. See run.sh.
rem Network: NuBus Ethernet card on QEMU's NAT, A/UX 10.0.2.15, telnet port 32125.
rem Screen: AUX_SCREEN=1024x768 (default), 640x480, 832x624 or 1152x870.
if not defined AUX_SCREEN set AUX_SCREEN=1024x768
for /f "tokens=1,2 delims=xX" %%a in ("%AUX_SCREEN%") do (
 set w=%%a
 set h=%%b
)
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "A/UX 1.1 68030 Macintosh IIx" ^
 -M macii,video=lemufb -m 32 -bios 97221136.rom ^
 -global nubus-lemufb.width=%w% -global nubus-lemufb.height=%h% ^
 -rtc base=localtime ^
 -drive file=pram.img,format=raw,if=mtd ^
 -drive file=aux11.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -nic user,model=ae6,hostfwd=tcp:127.0.0.1:32125-:23 ^
 -serial telnet:127.0.0.1:32025,server=on,wait=off ^
 -monitor stdio ^
 %*
