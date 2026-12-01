@echo off
cd /d "%~dp0"
rem AIX 5L 5.1 for Itanium (IA-64) on an HP i2000: one CPU, 2 GB RAM. See run.sh.
rem The window shows the CDE login. The terminal is the system console.
rem Ctrl-A c = QEMU monitor, Ctrl-A x = quit. Click in the window for the mouse, Ctrl-Alt-G lets it go.
rem Network: QEMU NAT, telnet 127.0.0.1 6523.
bin\windows-x86_64\qemu-system-ia64.exe ^
 -name "AIX 5.1 IA64 I2000" ^
 -M hp-i2000,nvram=nvram.bin,firmware-base=auto,usb=off -m 2G ^
 -vga ati -global ati-vga.guest_hwcursor=true -serial mon:stdio ^
 -drive file=aix51.qcow2,format=qcow2 ^
 -drive media=cdrom,readonly=on ^
 -nic user,model=pcnet,hostfwd=tcp:127.0.0.1:6523-:23 ^
 %*
