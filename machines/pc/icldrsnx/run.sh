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
# isapc, not pc: SeaBIOS makes IRQ 11 level-triggered on the i440FX, and the
# ISA aha154x on IRQ 11 then interrupts without end (Double Fault).
# The disk was installed with this geometry: keep it. The ICL IDE driver
# panics with more than 16 heads.
# cmd-during-drq: the ICL IDE driver sends SPECIFY before it reads the
# IDENTIFY data. Without it the kernel stops at disk init.
# aha154x at 0x330, IRQ 11, DMA 5 with the CD at SCSI ID 2: the adsc driver
# defaults. The CD drive is empty: in the monitor, change cd0 FILE.iso.
# et4000: ISA Tseng ET4000, for X at 1024x768 with 256 colours.
# WD8003E at 0x280, IRQ 3, as the ICL wd driver is set. The guest is
# 10.0.2.15; telnet localhost 27023 reaches it.
exec "$q" \
 -name "ICL DRS/NX V7L7 Pentium ISA PC" \
 -M isapc -cpu pentium -m 32 \
 -rtc base=1995-06-01 \
 -drive file=icldrsnx.qcow2,if=none,id=hd0,format=qcow2 \
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cmd-during-drq=on,cyls=1015,heads=16,secs=63 \
 -device aha154x,id=aha \
 -drive if=none,id=cd0,media=cdrom,readonly=on \
 -device scsi-cd,drive=cd0,bus=aha.0,scsi-id=2 \
 -vga none -device et4000 \
 -no-fd-bootchk -boot order=c,menu=off \
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:27023-:23 \
 -device wd8003,netdev=n0,iobase=0x280,irq=3 \
 -monitor stdio \
 "$@"
