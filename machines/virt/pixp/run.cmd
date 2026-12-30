@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-aarch64.exe ^
 -name "Windows XP ARM64 VIRT" ^
 -M virt,gic-version=2 -accel tcg,thread=multi -cpu cortex-a72 -smp 4 -m 2G ^
 -drive if=pflash,format=raw,readonly=on,file=bin\share\qemu\edk2-aarch64-code.fd ^
 -drive if=pflash,format=raw,file=efivars.fd ^
 -rtc base=localtime ^
 -device ramfb ^
 -device qemu-xhci -device usb-kbd -device usb-tablet ^
 -drive file=pixp.qcow2,if=none,id=hd0,format=qcow2 -device nvme,serial=pixp,drive=hd0 ^
 -device intel-hda -device hda-output ^
 -nic user,model=e1000e,hostfwd=tcp:127.0.0.1:6489-:3389 ^
 -monitor stdio ^
 %*
