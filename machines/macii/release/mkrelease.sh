#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a Macintosh IIx kit: the disk, the PRAM, the ROMs or the kernel, run.sh, run.cmd,
# README.txt and qemu-system-m68k for macOS, Linux and Windows.
# aux20: A/UX 2.0. VMDIR holds the disk root.img, the PRAM pram.img, Apple's ROM of the
# IIx 97221136.rom and the ROM of the 8*24 card 341-0868.bin.
# aux11: A/UX 1.1. VMDIR holds the disk aux11.img, the PRAM pram.img and Apple's ROM of the
# IIx 97221136.rom.
# aux07: A/UX 0.7. VMDIR holds the disk aux07.img, the PRAM pram.img and the kernel unix
# (the disk's /unix, for -kernel).
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the zeroed
# free space: zero it first (A/UX 2.0: ../../q800/release/ffszero.py on the A/UX root;
# A/UX 1.1: s5zero.py here, on the A/UX root, and zero the swap partition;
# A/UX 0.7: in the guest, a file of zeros that fills the disk, then rm).
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh aux20|aux11|aux07 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 aux20|aux11|aux07 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
case $os in
aux20) disk=root.img files="pram.img 97221136.rom 341-0868.bin" ;;
aux11) disk=aux11.img files="pram.img 97221136.rom" ;;
aux07) disk=aux07.img files="pram.img unix" ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in $disk $files; do
    [ -f "$vm/$f" ] || { echo "$0: no $vm/$f" >&2; exit 1; }
done
plats="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64"
for p in $plats; do
    [ -d "$bin/$p" ] || { echo "$0: no $bin/$p" >&2; exit 1; }
done
case $4 in
*.tar.lz) name=$(basename "$4" .tar.lz) ;;
*) echo "OUT must end in .tar.lz" >&2; exit 1 ;;
esac
out=$(cd "$(dirname "$4")" && pwd)/$(basename "$4")
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps"

qemu-img convert -O qcow2 "$vm/$disk" "$r/$os.qcow2"
for f in $files; do
    cp "$vm/$f" "$r/"
done
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
(cd "$r" && chmod 644 "$os.qcow2" $files)

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
