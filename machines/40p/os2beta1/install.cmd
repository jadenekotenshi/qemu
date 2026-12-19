@echo off
rem Installs OS/2 for PowerPC Beta 1 from the CD into hd0.img (540 MiB) and makes
rem cd-nb.iso (the same CD with its boot block zeroed) so that run.cmd boots the
rem installed HD and not the CD. The Blast utility's questions are on the SCREEN
rem and yours to answer (y then Enter, twice - see install.md); the bootloader
rem auto-boots from the CD after a short countdown, and the COM1 helper only
rem sends c at every kernel db> prompt (the beta's vm_map.c wiring assertion,
rem benign).
cd /d "%~dp0"
if not exist logs mkdir logs
set ISO=os2-ppc-b1-cd1-os.iso
set HD=hd0.img
set NB=cd-nb.iso
if not exist fw\P12H0456.IMG ( echo missing fw\P12H0456.IMG ^(see README.txt^) & exit /b 1 )
if not exist nvram.bin ( echo missing nvram.bin & exit /b 1 )
if not exist %ISO% ( echo missing %ISO% & exit /b 1 )
if exist %HD% (
    echo %HD% already exists - it may hold an installed system.
    echo Move it away first if you really want to reinstall.
    exit /b 1
)

rem 540 MiB is the validated size: the Blast fdisk needs 521 MiB for its fixed
rem 300+200+20 MiB layout plus one spare cylinder, and silently skips the boot
rem partition below that (the install then "completes" but the disk never boots).
echo %HD%: creating a new empty 540 MiB disk
powershell -NoProfile -Command "$f=[IO.File]::Create('%HD%');$f.SetLength(540MB);$f.Close()"

echo %NB%: creating a non-bootable copy of the CD (first 32 KB zeroed)
powershell -NoProfile -Command "Copy-Item '%ISO%' '%NB%'; $z=New-Object byte[] 32768; $fs=[IO.File]::Open('%NB%','Open','ReadWrite'); $fs.Write($z,0,32768); $fs.Close()"

echo.
echo The screen will ask (type the key, then press Enter - the prompts are
echo line-based, a lone keypress is not enough):
echo   'Do you want to run fdisk and format (Y or N)?'   -^>  y
echo   'WARNING: ... completely erase your hard disk ...' -^>  y
echo IMPORTANT: due to a bug, the installer treats any answer other than
echo y as a no, and the installation then fails with 'FS Mount failed'.
echo COM1 (logs\com1.log) is watched automatically; kernel db^> prompts get c.
echo When the screen says 'Install complete, Please turn computer off.',
echo quit QEMU (type quit in this window).
echo.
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
 -drive file=%HD%,if=none,id=hd0,format=raw ^
 -device scsi-hd,drive=hd0,scsi-id=6 ^
 -drive file=%ISO%,if=none,id=cd0,format=raw,readonly=on ^
 -device scsi-cd,drive=cd0,scsi-id=3 ^
 %*

echo.
powershell -NoProfile -Command "$b=New-Object byte[] 2; $fs=[IO.File]::OpenRead((Resolve-Path '%HD%')); $fs.Position=510; [void]$fs.Read($b,0,2); $p=New-Object byte[] 1; $fs.Position=482; [void]$fs.Read($p,0,1); $fs.Close(); if ($b[0] -ne 0x55 -or $b[1] -ne 0xAA) { Write-Host '%HD%: no MBR signature - the install did not complete.'; exit 1 }; if ($p[0] -ne 0x41) { Write-Host '%HD%: the PReP boot partition (type 0x41) is MISSING - the install disk is too small or the fdisk was skipped, see install.md.'; exit 1 }; Write-Host '%HD%: MBR ok (55 AA), PReP boot partition present.'"
if errorlevel 1 exit /b 1
dir %HD%
echo Install done. Run run.cmd to boot the installed OS/2.
