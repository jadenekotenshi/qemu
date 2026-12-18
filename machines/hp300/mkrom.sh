#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Make the boot ROM images of -M hp9k370 and -M hp9k380 from MAME's ROM
# sets, and take out the keyboard controller's firmware and the ROMs of
# the graphics cards.
#   sh mkrom.sh ROMDIR OUTDIR
# ROMDIR holds MAME's hp9k370.zip and hp9k380.zip, and for graphics
# dio98543.zip, dio98544.zip and dio98550.zip.
# Writes OUTDIR/hp9k370.rom, OUTDIR/hp9k380.rom, OUTDIR/1820-4784.bin and
# the card ROMs 1818-3907.bin (98543), 98544_1818-1999.bin and 98550a.bin.
set -e
[ $# -eq 2 ] || { echo "usage: $0 ROMDIR OUTDIR" >&2; exit 1; }
in=$1 out=$2
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
unzip -q -j -o "$in/hp9k370.zip" -d "$t/370"
unzip -q -j -o "$in/hp9k380.zip" -d "$t/380"
mkdir -p "$out"
python3 -I - "$t" "$out" <<'PY'
import sys
t, out = sys.argv[1], sys.argv[2]
# 370: 1818-4416 on the even bytes (D15-D8), 1818-4417 on the odd bytes
hi = open(t + '/370/1818-4416.bin', 'rb').read()
lo = open(t + '/370/1818-4417.bin', 'rb').read()
rom = bytearray(len(hi) * 2)
rom[0::2], rom[1::2] = hi, lo
open(out + '/hp9k370.rom', 'wb').write(rom)
# 380: one 16-bit EPROM, dumped low byte first
w = open(t + '/380/1818-5062_98754_9000-380_27c210.bin', 'rb').read()
rom = bytearray(len(w))
rom[0::2], rom[1::2] = w[1::2], w[0::2]
open(out + '/hp9k380.rom', 'wb').write(rom)
PY
cp "$t/380/1820-4784.bin" "$out/"
echo "wrote $out/hp9k370.rom $out/hp9k380.rom $out/1820-4784.bin"
for card in 98543 98544 98550; do
	if [ -f "$in/dio$card.zip" ]; then
		unzip -q -j -o "$in/dio$card.zip" -d "$out"
		echo "wrote the $card ROM from dio$card.zip"
	else
		echo "no $in/dio$card.zip: no gfx=$card"
	fi
done
