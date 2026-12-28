#!/bin/sh
# Build Run in 256 Colors with Retro68 in Docker (the image
# ghcr.io/autc04/retro68, amd64; Docker on Apple silicon runs it with
# Rosetta). It writes Run256.bin (MacBinary) here: copy it next to the game,
# e.g. hcopy -m Run256.bin ':Games:Pirates! Gold:Pirates! Gold (256 Colors)'
# (the VM off).
#
# ./build.sh [-a APP] [-d DEPTH] [-o OUT.bin] [APP.bin]
#   -a  the application started on a double-click (default Pirates! Gold)
#   -d  the depth in bits: 1, 2, 4, 8 (default), 16 or 32; 4 is 16 colours
#   -o  the output file (default Run256.bin)
#   APP.bin gives it the icon of that application (in MacBinary, e.g.
#   hcopy -m of the game); without it, its own icon (icon256.r).
app='Pirates! Gold'
depth=8
out=Run256.bin
while getopts a:d:o: o; do
	case $o in
	a) app=$OPTARG ;;
	d) depth=$OPTARG ;;
	o) out=$OPTARG ;;
	*) exit 2 ;;
	esac
done
shift $((OPTIND - 1))
case $depth in
1|2|4|8|16|32) ;;
*) echo "build.sh: depth must be 1, 2, 4, 8, 16 or 32" >&2; exit 2 ;;
esac
icon=
[ -n "$1" ] && icon=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
case $out in
/*) ;;
*) out=$PWD/$out ;;
esac
cd "$(dirname "$0")" || exit 1
if [ -n "$icon" ]; then
	python3 -I geticons.py "$icon" icons.r || exit 1
else
	cp icon256.r icons.r || exit 1
fi
# 'STR ' 128 and 129 as hex, so any Mac Roman name works
python3 -I - "$app" "$depth" <<'PY' || exit 1
import sys
out = []
for rid, s in ((128, sys.argv[1]), (129, sys.argv[2])):
    b = s.encode('mac_roman')
    if len(b) > 255:
        sys.exit('build.sh: name too long')
    out.append("data 'STR ' (%d) {\n\t$\"%s\"\n};" % (rid, (bytes([len(b)]) + b).hex().upper()))
open('target.r', 'w').write('/* %s, %s bits: made by build.sh */\n' % (sys.argv[1], sys.argv[2]) + '\n'.join(out) + '\n')
PY
docker run --rm --platform linux/amd64 -v "$PWD":/src -w /src \
	ghcr.io/autc04/retro68:latest sh -c '
	cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=/Retro68-build/toolchain/m68k-apple-macos/cmake/retro68.toolchain.cmake >/dev/null &&
	cmake --build build'
rc=$?
rm -f icons.r target.r
[ $rc = 0 ] || exit 1
cp build/Run256.bin "$out" && rm -rf build || exit 1
# Set the Finder's hasBundle flag, so that it shows the icon, and the
# MacBinary II header CRC again.
python3 -I - "$out" <<'PY' || exit 1
import sys
b = bytearray(open(sys.argv[1], 'rb').read())
b[73] |= 0x20
crc = 0
for c in b[:124]:
    crc ^= c << 8
    for _ in range(8):
        crc = ((crc << 1) ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xffff
b[124:126] = crc.to_bytes(2, 'big')
open(sys.argv[1], 'wb').write(b)
PY
ls -l "$out"
