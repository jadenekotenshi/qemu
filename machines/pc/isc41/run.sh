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
# A 486 PC AT: 16 MB, a Tseng ET4000 Super VGA with 2 MB (1280x1024 in
# 256 colours), a Sigma Designs LaserView Plus (1664x1200 black and white:
# it takes the window while its X server runs), a 504 MB IDE disk, a
# 1.44 MB 3.5" floppy drive and a WD8003E
# Ethernet card (IRQ 3, 0x280, 0xd0000) on QEMU's user network.
# cmd-during-drq: the IDE driver sends the next command before it reads
# IDENTIFY's data. cmd-delay-us: the disk stays busy 1 ms after a command
# without data (the 3.0 driver misses an interrupt that comes at once).
# kbd-reply-us: the keyboard answers 1 ms after a command, as a real one does.
exec "$q" \
 -name "INTERACTIVE UNIX 4.1 486 PC AT" \
 -M isapc,fd-bootchk=off -cpu 486 -m 16 \
 -rtc base=localtime \
 -global i8042.kbd-reply-us=1000 \
 -vga none -device et4000,vgamem_mb=2 -device laserview \
 -drive file=isc41.qcow2,if=none,id=hd0,format=qcow2 \
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cyls=1024,heads=16,secs=63,bios-chs-trans=none,cmd-during-drq=on,cmd-delay-us=1000 \
 -drive if=floppy,index=0,id=fd0 -global isa-fdc.fallback=144 \
 -boot order=c,menu=off \
 -serial telnet:127.0.0.1:20412,server=on,wait=off \
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:20413-:23 \
 -device wd8003,netdev=n0 \
 -monitor stdio \
 "$@"
