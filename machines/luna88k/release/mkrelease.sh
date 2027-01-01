#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a kit of the OMRON LUNA-88K: the disk, the NVRAM, the ROMs, run.sh,
# run.cmd, README.txt and qemu-system-m88k for macOS, Linux and Windows.
# openbsd80: OpenBSD 8.0. VMDIR holds openbsd.img, openbsd-nvram.bin and roms/.
# netbsd31: NetBSD 3.1. VMDIR holds netbsd.img, netbsd-nvram.bin and roms/.
# The disks are raw. roms/ has the two files of ../README.md.
# VMDIR is only read. The pack converts the disk to qcow2. The NVRAM is in the
# kit because it tells the ROM to boot by itself.
# BINDIR is STAGE/m88k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh openbsd80|netbsd31 VMDIR BINDIR OUT.tar.lz
set -e
usage() { echo "usage: $0 openbsd80|netbsd31 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
[ $# -eq 4 ] || usage
case $1 in
openbsd80) src=openbsd ;;
netbsd31) src=netbsd ;;
*) usage ;;
esac
os=$1
shift
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
vm=$1 bin=$2 kit=$here/../$os
roms="l122hi.ic92 l122lo.ic102"
for f in $src.img $src-nvram.bin $(for r in $roms; do echo "roms/$r"; done); do
    [ -f "$vm/$f" ] || { echo "$0: no $vm/$f" >&2; exit 1; }
done
plats="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64"
for p in $plats; do
    [ -d "$bin/$p" ] || { echo "$0: no $bin/$p" >&2; exit 1; }
done
case $3 in
*.tar.lz) name=$(basename "$3" .tar.lz) ;;
*) echo "OUT must end in .tar.lz" >&2; exit 1 ;;
esac
out=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps" "$r/roms"

qemu-img convert -f raw -O qcow2 "$vm/$src.img" "$r/$os.qcow2"
cp "$vm/$src-nvram.bin" "$r/nvram.bin"
for f in $roms; do
    cp "$vm/roms/$f" "$r/roms/"
done
chmod 644 "$r/$os.qcow2" "$r/nvram.bin" "$r/roms"/*
cp "$kit/run.sh" "$kit/README.txt" "$r/"
sed 's/$/\r/' "$kit/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
ls -l "$out"
