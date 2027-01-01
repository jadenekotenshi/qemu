#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NEWS-OS 5.0.1U (1991) on a Sony NEWS NWS-3260 laptop. See README.txt.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-mips64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-mips64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-mips64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-mips64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# SERIAL=1 ./run.sh: no window, a login in this terminal. Else the terminal holds the QEMU monitor.
# FD=file.img ./run.sh: a 1.44 MB floppy.
# Network: QEMU user networking (NAT). NEWS-OS has the fixed address 192.168.1.241, so QEMU is
# given that network: telnet port 32723 and rsh port 32714 on this host.
# Clock: 28 years back, as NEWS-OS 5.0.1U does not know the year 2000. The days of the week are right.
# Notes: machines/news/README.md in the QEMU source.
if [ -n "$SERIAL" ]; then
	set -- -serial stdio -display none -monitor none "$@"
else
	set -- -monitor stdio "$@"
fi
now=$(date -u -v-28y +%Y-%m-%dT%H:%M:%S 2>/dev/null ||
	date -u -d '28 years ago' +%Y-%m-%dT%H:%M:%S)
exec "$q" \
	-name "NEWS-OS 5.0.1U MIPS NWS-3260" \
	-M "nws3260,autoboot=on${SERIAL:+,serial-console=on}" -L rom \
	-rtc base="$now" \
	-drive file=newsos501.qcow2,format=qcow2,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
	${FD:+-drive "file=$FD,format=raw,if=floppy"} \
	-nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:32723-192.168.1.241:23,hostfwd=tcp:127.0.0.1:32714-192.168.1.241:514 \
	"$@"
