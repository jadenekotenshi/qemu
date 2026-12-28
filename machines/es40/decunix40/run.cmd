@echo off
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
bin\windows-%arch%\qemu-system-alpha.exe ^
 -name "Digital UNIX 4.0G ALPHA ES40" ^
 -M es40,cpu-mhz=800,rtc-base-year=1952 -cpu ev68cb -m 1024 ^
 -bios fw/cl67srmrom.exe ^
 -drive if=pflash,format=raw,file=flash.rom ^
 -vga none -device s3-trio64,vgamem_mb=4,bus=pci.0,addr=2,romfile=fw/86c764x1.bin ^
 -device lsi53c810,id=scsi0,bus=pci.0,addr=3 ^
 -drive if=none,id=hd0,file=decunix40.qcow2,format=qcow2 ^
 -device "scsi-hd,bus=scsi0.0,scsi-id=0,drive=hd0,vendor=DEC,product=RZ58     (C) DEC,ver=2000,serial=SRL0000,scsi_version=2" ^
 -drive if=none,id=cd0,media=cdrom,readonly=on ^
 -device "scsi-cd,bus=scsi0.0,scsi-id=4,drive=cd0,vendor=DEC,product=RRD42   (C) DEC,ver=4.5d,serial=SRL0000,scsi_version=2,quirk_mode_page_set_block_size=on" ^
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:14023-192.168.1.218:23,hostfwd=tcp:127.0.0.1:14014-192.168.1.218:514 -device tulip-de500,netdev=n0,bus=pci.0,addr=4 ^
 %*
