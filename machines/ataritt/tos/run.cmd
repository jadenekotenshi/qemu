@echo off
setlocal
cd /d "%~dp0"
rem the QEMU for x64 or ARM64 Windows
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
rem TOS 3.06 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM, 256 MB TT-RAM. See run.sh.
rem   run.cmd            the Crazy Dots II colour card and the TT's own mono screen (2 windows)
rem   run.cmd high       TT high, 1280x960 mono
rem   run.cmd mid        TT medium, 640x480 in 16 colours
rem   run.cmd low        TT low, 320x480 in 256 colours
rem   set MOUSE=grab     the mouse is always relative: click in the window to grab it
rem                      (default: seamless, no grab while GEM runs)
rem   set HOST_DIR=C:\path a folder of this computer as drive H: in TOS: files, folders
rem                      and programs (default: none)
rem Other options after the mode go to QEMU. Modem 1 is the LEMU serial gateway;
rem its folder for file transfers is files.
set video=crazydots
if not "%VIDEO%"=="" set video=%VIDEO%
set args=%*
for %%v in (crazydots high mid low) do if /i "%~1"=="%%v" set video=%%v
if /i "%~1"=="%video%" call set args=%%args:*%~1=%%
set m=rez=high,vme-video=crazydots2,vme-video-mb=2
set d=-display sdl
if /i "%video%"=="high" (set m=rez=high& set d=)
if /i "%video%"=="mid" (set m=rez=mid& set d=)
if /i "%video%"=="low" (set m=rez=low& set d=)
if /i "%MOUSE%"=="grab" set m=%m%,seamless=off
if "%HOST_DIR%"=="" goto nohost
set h=%HOST_DIR:,=,,%
set m=%m%,hostfs=%h%
:nohost
if not exist files mkdir files
bin\windows-%arch%\qemu-system-m68k.exe ^
 -name "Atari TOS 3.06 68030 ATARI TT" ^
 -M "ataritt,%m%,stram=10,nvram=tt.nvram" -m 256 -bios tos306us.img ^
 %d% -monitor stdio ^
 -drive file=tos.qcow2,format=qcow2,if=scsi,index=0 ^
 -nic user,model=atari-ethernec,net=192.168.1.0/24,host=192.168.1.1,dns=192.168.1.3 ^
 -chardev bbs,id=modem1,dir=files -serial chardev:modem1 ^
 %args%
