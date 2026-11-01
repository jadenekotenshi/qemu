#!/bin/sh
# RISC/os on the MIPS RC2030. Work in progress: only the V50 I/O processor runs.
# It tests the board, prints the results here and releases the R2000, which LEMU
# does not have yet. Ctrl-A x quits, Ctrl-A c switches to the monitor.
# Needs rs2030.bin and nvram.bin next to this script; make them from MAME's
# rs2030.zip with: python3 mkrom.py /path/to/rs2030.zip
# QEMU=/path/to/qemu-system-mips64 picks the LEMU binary.
cd "$(dirname "$0")" || exit 1
exec "${QEMU:-qemu-system-mips64}" -name "RISC/os 4.52 MIPS RC2030" \
  -M rc2030,nvram=nvram.bin -m 16 -bios rs2030.bin \
  -nographic "$@"
