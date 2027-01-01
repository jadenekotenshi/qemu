#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-sparc ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-sparc ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-sparc ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-sparc ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# OPENSTEP 4.2 for SPARC on a SPARCstation 20 (sun4m): 512 MB RAM (the PROM counts 448 MB: the
# CG14 takes one memory slot), a SCSI disk and the CG14 screen in 24 bit colour.
# irq-latency-us=250: the system hangs, often while it installs, when the disk answers at
# once. 250 microseconds is the recommended value; if it still hangs, try 500.
# Notes: machines/sun4m/README.md in the QEMU source.
# The firmware is Sun's OpenBoot 2.25 (bin/share/qemu/ss20-obp-2.25.bin). It keeps its
# settings in nvram.bin and starts the disk at SCSI target 3 by itself.
#   RES=1600x1280 ./run.sh             another screen size (default 1280x1024)
#   CD=/full/path/file.iso ./run.sh    a CD in the drive. To start from it, press Stop-A or
#                                      wait for the ok prompt, then type: boot cdrom
# filter-next answers the bootparam, NetInfo and time requests at boot, which otherwise
# waits a long time for them.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "OPENSTEP 4.2 SPARC SS-20" \
	-M SS-20 -bios ss20-obp-2.25.bin -m 512 \
	-global sysbus-esp.irq-latency-us=250 \
	-vga cg14 -g "${RES:-1280x1024}"x24 \
	-drive file=nvram.bin,if=none,id=nvram,format=raw -global sysbus-m48t08.drive=nvram \
	-drive file=os42.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=3,drive=hd0,vendor=SUN,product=SST31200N,removable=off \
	-drive if=none,id=cd0,media=cdrom,readonly=on${CD:+,format=raw,file="$CD"} \
	-device scsi-cd,scsi-id=6,drive=cd0 \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:42420-:23 \
	-net nic,model=lance,netdev=n0 \
	-object filter-next,id=next0,netdev=n0 \
	-monitor stdio \
	"$@"
