@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem the terminal holds ttya and the QEMU monitor: Ctrl-A c switches, Ctrl-A x quits
rem ssh -p 45122 user@localhost reaches the guest
bin\windows-%arch%\qemu-system-x86_64.exe ^
 -name "Solaris 11.4 X86_64 Q35" ^
 -M q35 -accel tcg,thread=multi -cpu max -smp 4 -m 4G -rtc base=utc ^
 -vga std ^
 -drive file=sol11.qcow2,if=none,id=hd0,format=qcow2 -device ide-hd,drive=hd0,bus=ide.0,bootindex=0 ^
 -drive if=none,id=cd0,media=cdrom,readonly=on -device ide-cd,drive=cd0,bus=ide.1 ^
 -nic user,model=e1000,hostname=sol11,hostfwd=tcp:127.0.0.1:45122-:22 ^
 -serial mon:stdio ^
 %*
