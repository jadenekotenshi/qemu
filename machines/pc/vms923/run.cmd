@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem OpenVMS x86-64 V9.2-3 on a q35 PC: 4 CPUs, 8 GB RAM. See run.sh.
rem The window is the VMS console. ssh port 9822, telnet 127.0.0.1 9823.
rem Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
bin\windows-%arch%\qemu-system-x86_64.exe ^
 -name "OpenVMS 9.2-3 X86_64 Q35" ^
 -M q35 -accel tcg,thread=multi -cpu max -smp 4 -m 8G -rtc base=localtime ^
 -drive if=pflash,format=raw,readonly=on,file=bin\share\qemu\edk2-x86_64-code.fd ^
 -drive if=pflash,format=raw,file=nvram.fd ^
 -drive file=vms923.qcow2,if=none,id=hd0,format=qcow2 -device ide-hd,drive=hd0,bus=ide.0,bootindex=0 ^
 -drive if=none,id=cd0,media=cdrom,readonly=on -device ide-cd,drive=cd0,bus=ide.1 ^
 -nic user,model=e1000,hostfwd=tcp:127.0.0.1:9822-:22,hostfwd=tcp:127.0.0.1:9823-:23 ^
 -serial mon:stdio ^
 %*
