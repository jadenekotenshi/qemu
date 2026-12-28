#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an ES40 kit: the disk, flash and firmware from VMDIR, run.sh,
# run.cmd and README.txt from ../GUEST, the binaries from BINDIR
# usage: pack.sh tru6451|decunix40|openvms84 VMDIR BINDIR OUT.tar.lz
#   VMDIR   holds GUEST.qcow2, flash.rom, fw/cl67srmrom.exe and
#           fw/86c764x1.bin; it is only read
#   BINDIR  STAGE/alpha of ../../release/stage.sh
set -e
[ $# -eq 4 ] || { echo "usage: $0 tru6451|decunix40|openvms84 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
g=$1 vm=$2 bin=$3
[ -f "$here/../$g/README.txt" ] || { echo "$0: no kit $g in $here/.." >&2; exit 1; }
for f in "$g.qcow2" flash.rom fw/cl67srmrom.exe fw/86c764x1.bin; do
    [ -f "$vm/$f" ] || { echo "$0: no $vm/$f" >&2; exit 1; }
done
plats="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64"
for p in $plats; do
    [ -d "$bin/$p" ] || { echo "$0: no $bin/$p" >&2; exit 1; }
done
out=$(cd "$(dirname "$4")" && pwd)/$(basename "$4")
k=${g}es40-lemu
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$k
mkdir -p "$r/bin/share/qemu/keymaps" "$r/fw"

qemu-img convert -O qcow2 "$vm/$g.qcow2" "$r/$g.qcow2"
cp "$vm/flash.rom" "$r/"
cp "$vm/fw/cl67srmrom.exe" "$vm/fw/86c764x1.bin" "$r/fw/"
cp "$here/../$g/run.sh" "$here/../$g/README.txt" "$r/"
sed 's/$/\r/' "$here/../$g/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$k" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
