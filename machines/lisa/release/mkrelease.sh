#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# Pack a Lisa or Mac XL kit: its hard disk, ROMs and diskettes, run.sh, run.cmd,
# README.txt and qemu-system-m68k for macOS, Linux and Windows.
# KIT is a folder next to this one, such as los31 or macxl (see ../README.md).
# VMDIR holds the kit's files: the hard disk that run.sh names (profile.aif or
# widget.aif, AaruFormat with the blocks' tags), the ROMs, pram.bin if the Lisa has
# kept its parameter memory, and any diskettes that come with the kit. It is only
# read; every file in it goes into the kit but run.sh, run.cmd and README.txt, which
# come from KIT.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh KIT VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 KIT VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
kit=$1 vm=$2 bin=$3
[ -f "$here/../$kit/run.sh" ] || { echo "unknown kit: $kit" >&2; exit 1; }
# the hard disk, as run.sh names it
disk=$(sed -n 's/.*-drive file=\([^,]*\.aif\),if=ide.*/\1/p' "$here/../$kit/run.sh")
[ -n "$disk" ] || { echo "$0: cannot read $kit/run.sh" >&2; exit 1; }
[ -f "$vm/$disk" ] || { echo "$0: no $vm/$disk" >&2; exit 1; }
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

# the disk keeps its tags only as AaruFormat: copy it as it is
for f in "$vm"/*; do
    b=$(basename "$f")
    case $b in run.sh|run.cmd|README.txt|bin) continue ;; esac
    [ -f "$f" ] || continue
    cp "$f" "$r/$b"
    chmod 644 "$r/$b"
done
cp "$here/../$kit/run.sh" "$here/../$kit/README.txt" "$r/"
sed 's/$/\r/' "$here/../$kit/run.cmd" > "$r/run.cmd"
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
