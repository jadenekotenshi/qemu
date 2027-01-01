#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NEWS-OS 3.2 (December 1988) on a Sony NEWS PWS-1560 workstation. See README.txt.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# SERIAL=1 ./run.sh: no window, a login in this terminal. Else the terminal holds the QEMU monitor.
# FD=file.img ./run.sh: a 1.44 MB floppy.
# Network: QEMU user networking (NAT). NEWS-OS has the fixed address 192.168.1.245, so QEMU is
# given that network: telnet port 33123 and rsh port 33114 on this host.
# Clock: 28 years back, as NEWS-OS 3.2 does not know the year 2000. The days of the week are right.
# Notes: machines/news/README.md in the QEMU source.
if [ -n "$SERIAL" ]; then
	set -- -serial stdio -display none -monitor none "$@"
else
	set -- -monitor stdio "$@"
fi
now=$(date -u -v-28y +%Y-%m-%dT%H:%M:%S 2>/dev/null ||
	date -u -d '28 years ago' +%Y-%m-%dT%H:%M:%S)
exec "$q" \
	-name "NEWS-OS 3.2 68030 PWS-1560" \
	-M "nws1580,model=pws1560,autoboot=on${SERIAL:+,serial-console=on}" -L rom \
	-rtc base="$now" \
	-drive file=newsos32.qcow2,format=qcow2,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=CDC,product=94171-9,ver=5950 \
	${FD:+-drive "file=$FD,format=raw,if=floppy"} \
	-nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:33123-192.168.1.245:23,hostfwd=tcp:127.0.0.1:33114-192.168.1.245:514 \
	"$@"
