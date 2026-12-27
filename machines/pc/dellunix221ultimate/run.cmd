@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-i386.exe ^
 -name "Dell UNIX SVR4 2.2.1 Ultimate" ^
 -M pc-q35-11.2 -cpu n270 -m 2048 ^
 -rtc base=localtime -vga std ^
 -device ich9-ahci,id=sata,addr=05.0 ^
 -drive file=dellunix221.qcow2,if=none,id=hd0,format=qcow2 ^
 -device ide-hd,drive=hd0,bus=sata.1,cyls=1015,heads=16,secs=63,bios-chs-trans=none ^
 -device pcie-root-port,id=rp1,bus=pcie.0,addr=03.0,chassis=1,slot=1 ^
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:22231-:23 ^
 -device bcm5784,netdev=n0,bus=rp1 ^
 -device ich9-intel-hda,addr=0f.0 -device hda-output ^
 -boot menu=off ^
 -monitor stdio ^
 %*
