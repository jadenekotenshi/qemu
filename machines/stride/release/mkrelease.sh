#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack the UniStride 2.1 kit: the disk, the ROM, the battery RAM, the p-System
# floppy, run.sh, run.cmd, README.txt and qemu-system-m68k for macOS, Linux and
# Windows. VMDIR holds unistride21.img, stride440.rom, cmos.img and psystem.img
# (the Preparation floppy, DK0112I). VMDIR is only read. The pack converts the
# disk to qcow2.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 3 ] || { echo "usage: $0 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
vm=$1 bin=$2 kit=$here/../unistride21
files="stride440.rom cmos.img psystem.img"
for f in unistride21.img $files; do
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
mkdir -p "$r/bin/share/qemu/keymaps"

qemu-img convert -O qcow2 "$vm/unistride21.img" "$r/unistride21.qcow2"
chmod 644 "$r/unistride21.qcow2"
for f in $files; do
    cp "$vm/$f" "$r/"
    chmod 644 "$r/$f"
done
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
