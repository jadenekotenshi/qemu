#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NEWS-OS 6.1.2 (1996) on a Sony NEWS NWS-4000 workstation. See README.txt.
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
# Network: QEMU user networking (NAT). NEWS-OS has the fixed address 192.168.1.247, so QEMU is
# given that network: telnet port 32863 and rsh port 32864 on this host.
# Notes: machines/news/README.md in the QEMU source.
if [ -n "$SERIAL" ]; then
	set -- -serial stdio -display none -monitor none "$@"
else
	set -- -monitor stdio "$@"
fi
exec "$q" \
	-name "NEWS-OS 6.1.2 MIPS NWS-4000" \
	-M "nws4000,autoboot=on,machine-id=0x11082d3a${SERIAL:+,serial-console=on}" -L rom \
	-drive file=newsos612.qcow2,format=qcow2,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=SEAGATE,product=ST12550N,ver=0014 \
	${FD:+-drive "file=$FD,format=raw,if=floppy"} \
	-nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:32863-192.168.1.247:23,hostfwd=tcp:127.0.0.1:32864-192.168.1.247:514 \
	"$@"
