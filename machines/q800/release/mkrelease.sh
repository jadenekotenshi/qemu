#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a Quadra 800 kit: the disk, the PRAM and the ROM, run.sh, run.cmd, README.txt and
# qemu-system-m68k for macOS, Linux and Windows.
# aux311: A/UX 3.1.1 on the Quadra 800. VMDIR holds the disk root.img, the PRAM of the
# built-in video pram-aux.img (AUX_VIDEO=builtin), the PRAM of the Portrait Display
# pram-portrait.img (for run-portrait.sh), the PRAMs of the NuBus card pram-lemufb.img
# (256 colours, for run.sh) and pram-hires.img (millions, for run-hires.sh) and Apple's
# ROM Quadra800.rom.
# machten23: Professional MachTen 2.3 on Mac OS 7.5.3. VMDIR holds the disk disk.img,
# the PRAM pram.img and Quadra800.rom, as the user's VM folder does.
# macos753: Mac OS 7.5.3 with LEMU's NuBus video card. VMDIR holds the disks macos.img
# (Macintosh HD) and extra.img (Extra HD), the PRAM pram.img and Quadra800.rom, as the
# user's VM folder does. The kit gets them as macos753.qcow2 and extra.qcow2.
# macminix: MacMinix 1.5.10.7 on Mac OS 7.5.3 in 24-bit mode. VMDIR holds the disk
# macminix.img, the PRAM pram.img (32-bit addressing off, the NuBus card) and
# Quadra800.rom.
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the zeroed
# free space.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh aux311|machten23|macos753|macminix VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 aux311|machten23|macos753|macminix VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
case $os in
aux311) disk=root.img pram=pram-aux.img extra="pram-portrait.img pram-lemufb.img pram-hires.img" disk2= ;;
machten23) disk=disk.img pram=pram.img extra= disk2= ;;
macos753) disk=macos.img pram=pram.img extra= disk2=extra.img ;;
macminix) disk=macminix.img pram=pram.img extra= disk2= ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in "$disk" $disk2 "$pram" $extra Quadra800.rom; do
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
# a second disk: extra.img becomes extra.qcow2
if [ -n "$disk2" ]; then
    qemu-img convert -O qcow2 "$vm/$disk2" "$r/${disk2%.img}.qcow2"
    chmod 644 "$r/${disk2%.img}.qcow2"
fi
cp "$vm/$pram" "$r/pram.img"
cp "$vm/Quadra800.rom" "$r/"
for f in $extra; do
    cp "$vm/$f" "$r/"
    chmod 644 "$r/$f"
done
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
# other screens: run-portrait.sh, run-hires.sh and their .cmd
for f in "$here/../$os"/run-*.sh; do
    [ -f "$f" ] || continue
    cp "$f" "$r/"
    c=${f%.sh}.cmd
    sed 's/$/\r/' "$c" > "$r/$(basename "$c")"
done
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
chmod 644 "$r/$os.qcow2" "$r/pram.img" "$r/Quadra800.rom"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
