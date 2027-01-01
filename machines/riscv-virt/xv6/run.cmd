@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem xv6 with TCP/IP and a screen on a RISC-V virt machine: see run.sh and README.txt.
rem Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
bin\windows-%arch%\qemu-system-riscv64.exe ^
 -name "xv6 RISC-V VIRT" ^
 -M virt -bios none -kernel kernel -m 128M -smp 3 ^
 -global virtio-mmio.force-legacy=false ^
 -drive file=fs.img,if=none,id=hd0,format=raw -device virtio-blk-device,drive=hd0,bus=virtio-mmio-bus.0 ^
 -netdev user,id=net0,hostfwd=tcp:127.0.0.1:10907-:7 ^
 -device virtio-net-device,netdev=net0,csum=off,gso=off,guest_csum=off,bus=virtio-mmio-bus.1 ^
 -device ramfb ^
 -device virtio-keyboard-device,bus=virtio-mmio-bus.2 ^
 -device virtio-tablet-device,bus=virtio-mmio-bus.3 ^
 -serial mon:stdio ^
 %*
