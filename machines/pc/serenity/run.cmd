@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem SerenityOS (git master, x86_64) on a PC: 4 GB RAM, UEFI. See run.sh.
rem ssh -p 5522 anon@127.0.0.1 (password foo). Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
bin\windows-%arch%\qemu-system-x86_64.exe ^
 -name "SerenityOS X86_64 PC" ^
 -M pc -accel tcg,thread=multi -cpu max,-x2apic -smp 2 -m 4G ^
 -drive if=pflash,format=raw,readonly=on,file=bin\share\qemu\edk2-x86_64-code.fd ^
 -drive file=serenity.qcow2,if=none,id=hd0,format=qcow2 -device nvme,serial=serenity,drive=hd0 ^
 -vga none -device virtio-gpu-pci ^
 -device virtio-rng-pci ^
 -device ich9-intel-hda -device hda-output ^
 -nic user,model=e1000,hostfwd=tcp:127.0.0.1:5522-:22 ^
 -serial mon:stdio ^
 %*
