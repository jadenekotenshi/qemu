#!/bin/sh
# Build pc-bios/qemu_vga.ndrv, the Mac OS 8/9 video driver of the VGA on
# mac99: QemuMacDrivers (roms/QemuMacDrivers) with lemu-resize.diff, by
# Retro68 in Docker (the image ghcr.io/autc04/retro68, amd64; Docker on Apple
# silicon runs it with Rosetta). It needs Apple's Universal Interfaces 3.4
# C headers (MPW 3.5, "Interfaces&Libraries:Interfaces:CIncludes"), which
# LEMU does not have: give their folder.
#
#   sh build.sh CINCLUDES [OUT]     (OUT: pc-bios/qemu_vga.ndrv)
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
[ -d "$1" ] || { echo "usage: sh build.sh CINCLUDES [OUT]" >&2; exit 1; }
ci=$(cd "$1" && pwd)
out=${2:-$top/pc-bios/qemu_vga.ndrv}
src=$top/roms/QemuMacDrivers
[ -f "$src/QemuVGADriver/src/QemuVga.c" ] || {
	echo "first: git submodule update --init roms/QemuMacDrivers" >&2; exit 1; }
w=$(mktemp -d)
trap 'rm -rf "$w"' EXIT
mkdir -p "$w/src" "$w/ui"
# The sources and headers have Mac line ends in places
for f in "$src"/QemuVGADriver/src/* "$src"/shared/*; do
	LC_ALL=C tr '\r' '\n' < "$f" > "$w/src/${f##*/}"
done
(cd "$w/src" && patch -s -p1 < "$here/lemu-resize.diff")
# GCC knows neither #pragma options align (as pack) nor #cpu and #system
for f in "$ci"/*.h; do
	LC_ALL=C tr '\r' '\n' < "$f" | LC_ALL=C sed \
		-e 's/#pragma options align=mac68k/#pragma pack(push, 2)/' \
		-e 's/#pragma options align=power/#pragma pack(push, 8)/' \
		-e 's/#pragma options align=packed/#pragma pack(push, 1)/' \
		-e 's/#pragma options align=reset/#pragma pack(pop)/' \
		-e 's/#if #cpu(powerpc)/#if 1/' -e 's/#if #system(macos)/#if 1/' \
		> "$w/ui/${f##*/}"
done
docker run --rm --platform linux/amd64 -v "$w":/w -w /w/src \
	ghcr.io/autc04/retro68:latest sh -ec '
	t=/Retro68-build/toolchain/bin
	for f in DriverDoDriverIO DriverGestaltHandler DriverQDCalls MacDriverUtils QemuEdid QemuVga; do
		$t/powerpc-apple-macos-gcc -std=gnu99 -O2 -ffreestanding -fno-builtin \
			-fno-strict-aliasing -w -I/w/ui -I. -c $f.c -o $f.o
	done
	$t/powerpc-apple-macos-gcc -nostartfiles -nostdlib -o qemu_vga.xcoff *.o \
		-Wl,-bE:VideoDriver.exp -L/Retro68-build/toolchain/universal/libppc \
		-lDriverServicesLib -lNameRegistryLib -lVideoServicesLib -lPCILib \
		-lInterfaceLibForDriverServices -lDriverLoaderLib -lgcc 2>&1 |
		grep -v "cannot find entry symbol" || true
	$t/MakePEF qemu_vga.xcoff -o /w/qemu_vga.ndrv'
cp "$w/qemu_vga.ndrv" "$out"
ls -l "$out"
