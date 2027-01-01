#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack the UniOS-U 1.40 kit for the OMRON LUNA-68K: the disk, the ROMs, run.sh,
# run.cmd, README.txt and qemu-system-m68k for macOS, Linux and Windows.
# VMDIR holds unios.img (raw) and roms/ with the six ROM files of ../README.md.
# VMDIR is only read. The pack converts the disk to qcow2. The NVRAM is not in
# the kit: the machine makes it at the first stop.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 3 ] || { echo "usage: $0 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
vm=$1 bin=$2 kit=$here/../unios140
roms="0283__ac__8117__1.05.ic88 8145__h__3.24.ic108 8145__l__3.24.ic100
    jaw-2500__rom0__v1.21.rom0 jaw-2500__rom1__v1.21.rom1 8112_v1_1.ic54"
for f in unios.img $(for r in $roms; do echo "roms/$r"; done); do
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

qemu-img convert -f raw -O qcow2 "$vm/unios.img" "$r/unios140.qcow2"
for f in $roms; do
    cp "$vm/roms/$f" "$r/roms/"
done
chmod 644 "$r/unios140.qcow2" "$r/roms"/*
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
