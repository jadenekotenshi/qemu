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
# QNX 4.25 with Photon 1.14: a Pentium III with 256 MB, a VMware SVGA II
# (Photon's Pg.vmware, 1280x1024), the VMware mouse (vmport, absolute), an
# 8 GB IDE disk, an IDE CD-ROM and an AMD PCnet on QEMU's user network.
# QNX's IDE and PCnet drivers use bus-master DMA but never turn on Bus
# Master in the PCI command register: bios-bus-master turns it on.
# CD=file.iso ./run.sh puts a CD in the drive.
exec "$q" \
 -name "QNX 4.25 PENTIUM3 PC" \
 -nodefaults -M pc,vmport=on -cpu pentium3 -m 256 \
 -rtc base=localtime \
 -vga vmware \
 -global piix3-ide.bios-bus-master=on \
 -drive file=qnx425.qcow2,if=none,id=hd0,format=qcow2 \
 -device ide-hd,drive=hd0,bus=ide.0,unit=0 \
 -drive "if=none,id=cd0,media=cdrom,readonly=on${CD:+,file=$CD}" \
 -device ide-cd,drive=cd0,bus=ide.1,unit=0 \
 -global pcnet.bios-bus-master=on \
 -nic user,model=pcnet,hostfwd=tcp:127.0.0.1:22425-:23 \
 -monitor stdio \
 "$@"
