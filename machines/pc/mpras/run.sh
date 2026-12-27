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
# MP-RAS keeps its fixed address 192.168.1.115: QEMU's NAT network is
# 192.168.1.0/24, with the gateway and DNS at 192.168.1.1 and this
# computer at 192.168.1.10. telnet localhost 25323 reaches it.
# piix4 and bios-bus-master: the kernel knows the PIIX4 IDE controller, and
# wants bus mastering on for the disk and the network card, as a BIOS
# leaves it.
# dma-busy: the disk driver waits for BSY after a DMA command. Without it
# the driver resets the controller again and again.
# drive-type=144: the floppy driver does not know QEMU's 2.88 MB drive.
# The serial port is this terminal: press Enter for a login. Ctrl-A C is
# the QEMU monitor.
exec "$q" \
 -name "NCR MP-RAS 3.02.05 Pentium III PC" \
 -M pc-i440fx-11.2,x-south-bridge=piix4 -cpu pentium3 -m 256 \
 -rtc base=localtime \
 -vga std \
 -global piix4-ide.bios-bus-master=on -global ide-hd.dma-busy=on \
 -drive file=mpras.qcow2,if=ide,index=0,format=qcow2 \
 -drive if=none,id=floppy0 -device floppy,unit=0,drive=floppy0,drive-type=144 \
 -boot order=c,menu=off \
 -serial mon:stdio \
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:25323-192.168.1.115:23 \
 -device e1000,netdev=n0,bios-bus-master=on \
 "$@"
