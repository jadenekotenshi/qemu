@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem MIT's own xv6 for RISC-V, unchanged: a serial console only, in this window.
rem Ctrl-A x = quit, Ctrl-A c = QEMU monitor.
bin\windows-%arch%\qemu-system-riscv64.exe ^
 -name "xv6 MIT RISC-V VIRT" ^
 -M virt -bios none -kernel kernel-mit -m 128M -smp 3 ^
 -global virtio-mmio.force-legacy=false ^
 -drive file=fs-mit.img,if=none,id=hd0,format=raw -device virtio-blk-device,drive=hd0,bus=virtio-mmio-bus.0 ^
 -nographic ^
 %*
