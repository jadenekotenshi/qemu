@echo off
setlocal
cd /d "%~dp0"
rem four QNX 4.25 nodes on a private LAN, as cluster.sh: node 1 on qnx425.qcow2,
rem nodes 2 to 4 on node2.qcow2 to node4.qcow2, all as snapshots
set arch=x86_64
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" set arch=arm64
if /i "%PROCESSOR_ARCHITEW6432%"=="ARM64" set arch=arm64
set q=bin\windows-%arch%\qemu-system-i386.exe
set pc=-nodefaults -M pc,vmport=on -cpu pentium3 -m 256 -rtc base=localtime -vga vmware -global piix3-ide.bios-bus-master=on -global pcnet.bios-bus-master=on -device ide-hd,drive=hd0,bus=ide.0,unit=0
start "" %q% -name "QNX 4.25 node 1" %pc% ^
 -drive file=qnx425.qcow2,if=none,id=hd0,format=qcow2,snapshot=on ^
 -drive if=none,id=cd0,media=cdrom,readonly=on ^
 -device ide-cd,drive=cd0,bus=ide.1,unit=0 ^
 -netdev user,id=u,hostfwd=tcp:127.0.0.1:22425-:23 ^
 -netdev hubport,id=hu,hubid=0,netdev=u ^
 -netdev hubport,id=hn,hubid=0 -device pcnet,netdev=hn,mac=52:54:00:04:25:11 ^
 -netdev stream,id=s2,server=on,addr.type=inet,addr.host=127.0.0.1,addr.port=22442 ^
 -netdev hubport,id=h2,hubid=0,netdev=s2 ^
 -netdev stream,id=s3,server=on,addr.type=inet,addr.host=127.0.0.1,addr.port=22443 ^
 -netdev hubport,id=h3,hubid=0,netdev=s3 ^
 -netdev stream,id=s4,server=on,addr.type=inet,addr.host=127.0.0.1,addr.port=22444 ^
 -netdev hubport,id=h4,hubid=0,netdev=s4 %*
timeout /t 1 /nobreak >nul
for %%n in (2 3 4) do start "" %q% -name "QNX 4.25 node %%n" %pc% ^
 -drive file=node%%n.qcow2,if=none,id=hd0,format=qcow2,snapshot=on ^
 -netdev stream,id=s,server=off,addr.type=inet,addr.host=127.0.0.1,addr.port=2244%%n,reconnect-ms=1000 ^
 -device pcnet,netdev=s,mac=52:54:00:04:25:1%%n %*
