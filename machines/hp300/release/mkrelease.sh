#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an HP 9000/300 kit: the disk, the ROMs, run.sh, run.cmd, README.txt and
# qemu-system-m68k for macOS, Linux and Windows.
# hpux910: HP-UX 9.10 on the HP 9000/370. VMDIR holds the disk hpux910.qcow2
# and rom/ from ../mkrom.sh, as the user's VM folder does.
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the
# zeroed free space and the snapshots.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# hpux70: HP-UX 7.0 on the HP 9000/370. VMDIR holds the disks hpux70.qcow2 and
# frame.qcow2 (FrameMaker 2.1X on /usr/frame), and rom/.
# hpux70tape: HP-UX 7.0 installed from tapes. VMDIR holds hpux70tape.qcow2 and rom/.
# usage: mkrelease.sh hpux910|hpux70|hpux70tape VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 hpux910|hpux70|hpux70tape VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
case $os in
hpux910) disks=hpux910.qcow2 ;;
hpux70) disks="hpux70.qcow2 frame.qcow2" ;;
hpux70tape) disks=hpux70tape.qcow2 ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
roms="hp9k370.rom hp9k380.rom 1820-4784.bin 98550a.bin 98544_1818-1999.bin 1818-3907.bin"
for f in $disks $(for r in $roms; do echo "rom/$r"; done); do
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
mkdir -p "$r/bin/share/qemu/keymaps" "$r/rom"

for d in $disks; do
    qemu-img convert -O qcow2 "$vm/$d" "$r/$d"
    chmod 644 "$r/$d"
done
for f in $roms; do
    cp "$vm/rom/$f" "$r/rom/"
    chmod 644 "$r/rom/$f"
done
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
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
