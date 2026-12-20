#!/bin/sh
# RISC/os 4.52 on the MIPS RC2030. At the PROM prompt (>>) type: boot
# At the sash prompt type: boot -f dksd(0,0,0)unix
# The console is SCC channel A (tty0). Ctrl-A x quits, Ctrl-A c switches to
# the monitor.
# -icount shift=6 runs the R2000 about as fast as the real one: the PROM waits
# for the IOP in counted loops.
# Needs rs2030.bin and nvram.bin next to this script (python3 mkrom.py
# /path/to/rs2030.zip) and hd.img, a raw disk image (for example
# chdman extracthd -i hd.chd -o hd.img).
# QEMU=/path/to/qemu-system-mips64 picks the LEMU binary.
cd "$(dirname "$0")" || exit 1
exec "${QEMU:-qemu-system-mips64}" -name "RISC/os 4.52 MIPS RC2030" \
  -M rc2030,nvram=nvram.bin -m 16 -bios rs2030.bin -icount shift=6 \
  -drive file=hd.img,format=raw,if=scsi,index=0 \
  -nographic "$@"
