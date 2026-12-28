@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Power MachTen 4.1.4 on Mac OS 9.2.2, Power Mac G4 (mac99): 512 MB RAM, 1024x768 screen. See run.sh.
rem MAC_W and MAC_H set the start size of the screen.
rem Resize the window or go full screen (Ctrl-Alt-F) and Mac OS takes its size; MAC_RESIZE=off stops it.
if not defined MAC_W set MAC_W=1024
if not defined MAC_H set MAC_H=768
if not defined MAC_RESIZE set MAC_RESIZE=on
bin\windows-%arch%\qemu-system-ppc.exe ^
 -name "Power MachTen 4.1.4 G4 MAC99" ^
 -M mac99,via=cuda,abs-mouse=on -m 512 ^
 -g %MAC_W%x%MAC_H%x32 -device VGA,resize=%MAC_RESIZE% ^
 -drive file=machten414.qcow2,format=qcow2,media=disk,if=ide,index=0 ^
 -boot c ^
 -nic user,model=sungem,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:41823-192.168.1.15:23,hostfwd=tcp:127.0.0.1:41821-192.168.1.15:21 ^
 -monitor stdio ^
 %*
