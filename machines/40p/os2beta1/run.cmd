@echo off
rem Boots the INSTALLED OS/2 for PowerPC Beta 1: hd0.img plus cd-nb.iso, both
rem made by install.cmd. The COM1 helper only watches for the beta kernel's
rem db> debugger and sends c (see install.md).
cd /d "%~dp0"
if not exist logs mkdir logs
for %%f in (fw\P12H0456.IMG nvram.bin hd0.img cd-nb.iso) do (
    if not exist %%f (
        echo %%f not found - run install.cmd first ^(see install.md^)
        exit /b 1
    )
)
start "" /min powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File os2beta1-com1.ps1
bin\windows-x86_64\qemu-system-ppc.exe ^
 -name "OS/2 Beta 1 POWERPC 40P" ^
 -M 40p,vga-bar=on -cpu 601 -m 128 ^
 -bios fw\P12H0456.IMG ^
 -drive file=nvram.bin,if=none,id=nvram,format=raw -global isa-m48t59.drive=nvram ^
 -global mc146818rtc.base_year=1900 ^
 -vga none -device s3-trio,model=1,vram_size_mb=2 ^
 -global lsi53c810.select-latency-us=200 -global lsi53c810.select-timeout=on ^
 -global raven-pcihost.prep-non-contiguous-io=on ^
 -monitor stdio ^
 -chardev socket,id=com1,host=127.0.0.1,port=4556,server=on,wait=off,logfile=logs\com1.log -serial chardev:com1 ^
 -drive file=hd0.img,if=none,id=hd0,format=raw ^
 -device scsi-hd,drive=hd0,scsi-id=6 ^
 -drive file=cd-nb.iso,if=none,id=cd0,format=raw,readonly=on ^
 -device scsi-cd,drive=cd0,scsi-id=3 ^
 %*
