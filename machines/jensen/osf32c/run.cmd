@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-alpha.exe ^
 -name "Digital UNIX 3.2C ALPHA JENSEN" ^
 -M jensen,rtc-ram-file=rtc.bin,mach32=on -m 128 ^
 -rtc base=utc ^
 -drive if=pflash,index=0,format=raw,file=feprom0.bin ^
 -drive if=pflash,index=1,format=raw,file=feprom1.bin ^
 -device jensen-aha1742,id=scsi0 ^
 -drive if=none,id=hd0,file=osf32c.qcow2,format=qcow2 ^
 -device scsi-hd,bus=scsi0.0,scsi-id=0,drive=hd0,vendor=DEC,product=RZ28,ver=435E ^
 -drive if=none,id=cd0,media=cdrom,readonly=on ^
 -device "scsi-cd,bus=scsi0.0,scsi-id=4,drive=cd0,vendor=DEC,product=RRD42   (C) DEC,ver=4.5d,physical_block_size=512,quirk_mode_page_set_block_size=on,quirk_mode_sense_rom_use_dbd=on,quirk_mode_sense_rom_wp=on,scsi_version=2" ^
 -drive if=floppy,index=0,id=fd0 ^
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:13323-192.168.1.133:23,hostfwd=tcp:127.0.0.1:13814-192.168.1.133:514 -device jensen-de422,netdev=n0 ^
 %*
