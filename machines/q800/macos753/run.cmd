@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Mac OS 7.5.3 on a Quadra 800 (q800): 68040, 256 MB RAM, NuBus video card at 1920x1080, two SCSI disks. See run.sh.
rem MAC_W and MAC_H set the start size of the screen, MAC_MEM the RAM in MB.
rem Resize the window or go full screen (Ctrl-Alt-F) and Mac OS takes its size; MAC_RESIZE=off stops it.
if not defined MAC_W set MAC_W=1920
if not defined MAC_H set MAC_H=1080
if not defined MAC_MEM set MAC_MEM=256
if not defined MAC_RESIZE set MAC_RESIZE=on
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "Mac OS 7.5.3 68040 Quadra 800" ^
 -M q800,builtin-video=off,abs-mouse=on -m %MAC_MEM% -bios Quadra800.rom ^
 -device nubus-lemufb,width=%MAC_W%,height=%MAC_H%,resize=%MAC_RESIZE% ^
 -drive file=pram.img,format=raw,if=mtd ^
 -drive file=macos753.qcow2,if=none,id=hd0,format=qcow2 ^
 -device scsi-hd,scsi-id=0,drive=hd0 ^
 -drive file=extra.qcow2,if=none,id=hd1,format=qcow2 ^
 -device scsi-hd,scsi-id=1,drive=hd1 ^
 -drive if=none,id=cd0,media=cdrom ^
 -device scsi-cd,scsi-id=3,drive=cd0 ^
 -nic user,model=dp83932 ^
 -monitor stdio ^
 %*
