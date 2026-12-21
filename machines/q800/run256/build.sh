#!/bin/sh
# Build Run in 256 Colors with Retro68 in Docker (the image
# ghcr.io/autc04/retro68, amd64; Docker on Apple silicon runs it with
# Rosetta). It writes Run256.bin (MacBinary) here: copy it next to the game,
# e.g. hcopy -m Run256.bin ':Games:Pirates! Gold:Pirates! Gold (256 Colors)'
# (the VM off).
#
# ./build.sh APP.bin gives it the icon of that application (in MacBinary,
# e.g. hcopy -m of the game); without it, its own icon (icon256.r).
cd "$(dirname "$0")" || exit 1
if [ -n "$1" ]; then
	python3 -I geticons.py "$1" icons.r || exit 1
else
	cp icon256.r icons.r || exit 1
fi
docker run --rm --platform linux/amd64 -v "$PWD":/src -w /src \
	ghcr.io/autc04/retro68:latest sh -c '
	cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=/Retro68-build/toolchain/m68k-apple-macos/cmake/retro68.toolchain.cmake >/dev/null &&
	cmake --build build'
rc=$?
rm -f icons.r
[ $rc = 0 ] || exit 1
cp build/Run256.bin . && rm -rf build || exit 1
# Set the Finder's hasBundle flag, so that it shows the icon, and the
# MacBinary II header CRC again.
python3 -I - <<'PY' || exit 1
b = bytearray(open('Run256.bin', 'rb').read())
b[73] |= 0x20
crc = 0
for c in b[:124]:
    crc ^= c << 8
    for _ in range(8):
        crc = ((crc << 1) ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xffff
b[124:126] = crc.to_bytes(2, 'big')
open('Run256.bin', 'wb').write(b)
PY
ls -l Run256.bin
