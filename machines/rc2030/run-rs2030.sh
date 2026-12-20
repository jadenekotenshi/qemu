#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# RISC/os 4.52 on the MIPS RS2030 workstation: 1280x1024 graphics, keyboard
# and mouse. At the PROM prompt (>>) type: boot
# At the sash prompt type: boot -f dksd(0,0,0)unix
# The console is the screen. The terminal is tty1 (put a getty on it in
# /etc/inittab). Click in the window to give the mouse to the guest.
# -icount shift=6 runs the R2000 about as fast as the real one: the PROM waits
# for the IOP in counted loops.
# Needs rs2030.bin and nvram.bin next to this script (python3 mkrom.py
# /path/to/rs2030.zip) and hd.img, a raw disk image (for example
# chdman extracthd -i hd.chd -o hd.img).
# QEMU=/path/to/qemu-system-mips64 picks the LEMU binary.
cd "$(dirname "$0")" || exit 1
exec "${QEMU:-qemu-system-mips64}" -name "RISC/os 4.52 MIPS RS2030" \
  -M rs2030,nvram=nvram.bin -m 16 -bios rs2030.bin -icount shift=6 \
  -drive file=hd.img,format=raw,if=scsi,index=0 \
  -serial stdio -monitor none "$@"
