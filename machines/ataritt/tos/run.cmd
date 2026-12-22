@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem TOS 3.06 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM, 256 MB TT-RAM. See run.sh.
rem Modem 1 is the LEMU serial gateway; its folder for file transfers is files.
if not exist files mkdir files
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "Atari TOS 3.06 68030 ATARI TT" ^
 -M ataritt,monitor=mono,stram=10,nvram=tt.nvram -m 256 -bios tos306us.img ^
 -monitor stdio ^
 -drive file=tos.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,model=atari-ethernec,net=192.168.1.0/24,host=192.168.1.1,dns=192.168.1.3 ^
 -chardev bbs,id=modem1,dir=files -serial chardev:modem1 ^
 %*
