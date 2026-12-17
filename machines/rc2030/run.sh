#!/bin/sh
# RISC/os on the MIPS RC2030. Work in progress: the V50 I/O processor tests the
# board and starts the R2000, which runs the PROM up to the SCSI disks (no SCSI
# yet). Ctrl-A x quits, Ctrl-A c switches to the monitor.
# -icount shift=6 runs the R2000 about as fast as the real one: the PROM waits
# for the IOP in counted loops.
# Needs rs2030.bin and nvram.bin next to this script; make them from MAME's
# rs2030.zip with: python3 mkrom.py /path/to/rs2030.zip
# QEMU=/path/to/qemu-system-mips64 picks the LEMU binary.
cd "$(dirname "$0")" || exit 1
exec "${QEMU:-qemu-system-mips64}" -name "RISC/os 4.52 MIPS RC2030" \
  -M rc2030,nvram=nvram.bin -m 16 -bios rs2030.bin -icount shift=6 \
  -nographic "$@"
