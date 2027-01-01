#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-i386 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-i386 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-i386 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-i386 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# NeXTSTEP 3.3 for Intel on a PC: Pentium, 128 MB, a Tseng ET4000 (1024x768 in four
# greys), an Adaptec AHA-1540B with a disk and a CD drive, an AMD PCnet-32 (VESA
# local bus) and a Sound Blaster 16.
# fw/aha1540b320_330.bin: Adaptec's AHA-1540B BIOS 3.20 for port 330h, which starts
# the disk. It reaches only the first 1 GB.
# edge-irqs=0xc00: SeaBIOS makes IRQ 10 and 11 level-triggered (for PCI); the network
# card (10) and the Adaptec (11) need them edge-triggered, as on a real ISA PC.
# The mouse and the keyboard need two switches, which are off by default because
# no other guest wants them (machines/pc/OPENSTEP.md in the QEMU source):
#   mouse-throttle: the mouse's bytes come 1 ms apart, as from a real mouse.
#   cascade-drop: a withdrawn interrupt cannot block the mouse and keyboard.
# usb=off: they are PS/2 devices, and this system has no USB.
#   CD=/full/path/file.iso ./run.sh       a CD in the drive
#   FLOPPY=/full/path/file.img ./run.sh   a floppy in the drive; it starts from it
# filter-next answers the bootparam, NetInfo and time requests at boot, which
# otherwise waits a long time for them.
# The terminal holds the QEMU monitor.
exec "$q" \
 -name "NeXTSTEP 3.3 Pentium PC" \
 -M pc,usb=off -cpu pentium -m 128 \
 -global i8042.mouse-throttle=on -global isa-i8259.cascade-drop=on \
 -global isa-i8259-pic.edge-irqs=0xc00 \
 -vga none -device et4000 \
 -boot order=ac,menu=off \
 -device aha154x,id=scsi0,romfile=fw/aha1540b320_330.bin \
 -drive file=ns33.qcow2,if=none,id=hd0,format=qcow2 \
 -device scsi-hd,bus=scsi0.0,scsi-id=0,drive=hd0 \
 -drive if=none,id=cd0,media=cdrom,readonly=on${CD:+,format=raw,file="$CD"} \
 -device scsi-cd,bus=scsi0.0,scsi-id=6,drive=cd0 \
 -drive if=floppy,index=0,id=fd0${FLOPPY:+,format=raw,file="$FLOPPY"} \
 -device am79c965,netdev=n0 \
 -device sb16,dma16=7 \
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:33486-:23 \
 -object filter-next,id=next0,netdev=n0 \
 -monitor stdio \
 "$@"
