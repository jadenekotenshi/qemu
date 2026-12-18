@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem Solaris 2.1 on a SPARCstation 20 (sun4m): 512 MB RAM, cg3 screen at 1024x768. See run.sh.
rem The terminal holds ttya and the QEMU monitor: Ctrl-A c switches, Ctrl-A x quits.
rem Solaris 2.1 can't count past 1999: its clock is set 28 years back (56 from 2028).
for /f %%t in ('powershell -NoProfile -Command "$d=(Get-Date).ToUniversalTime().AddYears(-28); if ($d.Year -ge 2000) {$d=$d.AddYears(-28)}; $d.ToString('yyyy-MM-ddTHH:mm:ss')"') do set rtc=%%t
bin\windows-%arch%\qemu-system-sparc.exe ^
 -name "Solaris 2.1 SPARC SS-20" ^
 -rtc base=%rtc% ^
 -M SS-20 -bios ss20-obp-2.25.bin -m 512 ^
 -vga cg3 -serial mon:stdio ^
 -drive file=nvram.bin,if=none,id=nvram,format=raw -global sysbus-m48t08.drive=nvram ^
 -drive file=sol21.qcow2,if=scsi,bus=0,unit=3,format=qcow2 ^
 -nic user,model=lance,hostname=sol21,hostfwd=tcp:127.0.0.1:42123-:23 ^
 %*
