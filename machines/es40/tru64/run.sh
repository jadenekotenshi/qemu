#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Tru64 UNIX V5.1B on an AlphaServer ES40: EV68CB at 800 MHz, 1 GB RAM.
# An example: there is no kit. See ../README.md for the files.
# At P00>>> type "boot dka0"; "boot dka400" starts the installer on the CD.
# The console is the S3 Trio64 (CDE at 1280x1024). NOVGA=1 ./run.sh -nographic:
# no window, SRM and UNIX on this terminal; Ctrl-A C switches to the monitor.
# SMP=2 ./run.sh: two CPUs.
# The network is QEMU's user network (tu0): the guest is 10.0.2.15, the host
# side 10.0.2.2. telnet 127.0.0.1 6423.
cd "$(dirname "$0")" || exit 1
vga="-device s3-trio64,vgamem_mb=4,bus=pci.0,addr=2,romfile=86c764x1.bin"
[ -n "$NOVGA" ] && vga=
exec "${QEMU:-qemu-system-alpha}" \
	-name "Tru64 UNIX 5.1B ALPHA ES40" \
	-M es40,cpu-mhz=800,rtc-base-year=1952 -cpu ev68cb \
	-smp "${SMP:-1}" -m 1024 \
	-bios cl67srmrom.exe \
	-drive if=pflash,format=raw,file=flash.rom \
	-vga none $vga \
	-device lsi53c810,id=scsi0,bus=pci.0,addr=3 \
	-drive if=none,id=hd0,file=tru64.img,format=raw \
	-device scsi-hd,bus=scsi0.0,scsi-id=0,drive=hd0,vendor=DEC,product="RZ58     (C) DEC",ver=2000,scsi_version=2 \
	-drive if=none,id=cd0,file=tru64.iso,format=raw,readonly=on \
	-device scsi-cd,bus=scsi0.0,scsi-id=4,drive=cd0,vendor=DEC,product="RRD42   (C) DEC",ver=4.5d,scsi_version=2,quirk_mode_page_set_block_size=on \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:6423-:23 \
	-device tulip-de500,netdev=n0,bus=pci.0,addr=4,mac=52:54:00:4f:53:64 \
	"$@"
