@echo off
cd /d "%~dp0"
rem HP-UX 11i v3 (B.11.31) for Itanium on an HP rx2660: one CPU, 4 GB RAM. See run.sh.
rem The window shows the CDE login. The terminal is the system console.
rem Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
bin\windows-x86_64\qemu-system-ia64.exe ^
 -name "HP-UX 11.31 IA64 RX2660" ^
 -M hp-rx2660,nvram=nvram.bin,firmware-console=serial -m 4G ^
 -use-usb-mouse-instead-of-tablet -serial mon:stdio ^
 -drive file=hpux1131.qcow2,format=qcow2 ^
 -drive media=cdrom,readonly=on ^
 -nic user,hostfwd=tcp:127.0.0.1:6423-:23,hostfwd=tcp:127.0.0.1:6422-:22 ^
 %*
