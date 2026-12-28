#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-alpha ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-alpha ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-alpha ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-alpha ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
exec "$q" \
 -name "OpenVMS 8.4 ALPHA ES40" \
 -M es40,cpu-mhz=800 -cpu ev68cb -m 1024 \
 -rtc base=localtime \
 -bios fw/cl67srmrom.exe \
 -drive if=pflash,format=raw,file=flash.rom \
 -vga none -device s3-trio64,vgamem_mb=4,bus=pci.0,addr=2,romfile=fw/86c764x1.bin \
 -device lsi53c810,id=scsi0,bus=pci.0,addr=3 \
 -drive if=none,id=hd0,file=openvms84.qcow2,format=qcow2 \
 -device scsi-hd,bus=scsi0.0,scsi-id=0,drive=hd0,vendor=DEC,product='RZ58     (C) DEC',ver=2000,serial=SRL0000,scsi_version=2 \
 -drive if=none,id=cd0,media=cdrom,readonly=on \
 -device scsi-cd,bus=scsi0.0,scsi-id=4,drive=cd0,vendor=DEC,product='RRD42   (C) DEC',ver=4.5d,serial=SRL0000,scsi_version=2,quirk_mode_page_set_block_size=on \
 -netdev user,id=n0,hostname=a1,domainname=local.lan,hostfwd=tcp:127.0.0.1:18423-:23 -device tulip-de500,netdev=n0,bus=pci.0,addr=4 \
 "$@"
