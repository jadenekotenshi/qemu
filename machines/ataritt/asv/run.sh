#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Atari System V R4.0 UE12 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM, 32 MB TT-RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
q=${QEMU:-$q}
# TOS 3.06 (tos306us.img) starts the disk at SCSI ID 0. asv.nvram holds the
# 50 NVRAM bytes. The screen is TT high (1280 x 960, mono).
# The terminal holds the ST MFP serial port (the boot loader and the
# console messages) and the QEMU monitor (Ctrl-A C).
# Network: QEMU user networking on the Riebl card (ASV en0 10.0.2.15,
# gateway 10.0.2.2). telnet 127.0.0.1 2325, rsh -p 2516 127.0.0.1.
# Log in as root. Shut down with init 0.
exec "$q" \
	-name "Atari System V 68030 ATARI TT" \
	-M ataritt,nvram=asv.nvram -bios tos306us.img \
	-serial mon:stdio \
	-drive file=hd0.img,format=raw,if=scsi,index=0 \
	-nic user,model=atari-riebl,hostfwd=tcp:127.0.0.1:2325-:23,hostfwd=tcp:127.0.0.1:2516-:514 \
	"$@"
