#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an Atari TT030 kit: the disk, TOS, the NVRAM, run.sh, run.cmd, README.txt and
# qemu-system-m68k for macOS, Linux and Windows.
# asv: Atari System V. VMDIR holds the disk disks/hd0.img, TOS tos/tos306us.img and
# the NVRAM asv.nvram, as the user's VM folder does.
# asvcd: Atari System V with the Crazy Dots II. VMDIR as for asv; its disk has Xcd2
# and the Riebl at VME 0xE10000. The kit's disk is asv.qcow2 too.
# tos: TOS 3.06 with Geneva and NeoDesk. VMDIR holds disks/hd0.img and tos/tos306us.img;
# its NVRAM tt.nvram goes in if it is there. The kit gets an empty files folder, the
# serial gateway's folder.
# mint: FreeMiNT 1.19 with XaAES, TeraDesk and SpareMiNT 2. VMDIR holds disks/hd0.img
# and tos/tos306us.img, as for tos; the kit gets an empty files folder too.
# netbsd162, netbsd614: NetBSD/atari. VMDIR holds the disk OS.img and TOS tos306us.img.
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the
# zeroed free space.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# A kit folder's other run-*.sh and run-*.cmd go in too (netbsd614: run-crazydots).
# usage: mkrelease.sh asv|asvcd|tos|mint|netbsd162|netbsd614 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 asv|asvcd|tos|mint|netbsd162|netbsd614 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
disk=disks/hd0.img tos=tos/tos306us.img img=$1
case $os in
asv) nvram=asv.nvram need=asv.nvram ;;
asvcd) nvram=asv.nvram need=asv.nvram img=asv ;;
tos | mint) nvram=tt.nvram need= ;;
netbsd162|netbsd614) nvram=tt.nvram need= disk=$os.img tos=tos306us.img ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in $disk $tos $need; do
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

qemu-img convert -O qcow2 "$vm/$disk" "$r/$img.qcow2"
cp "$vm/$tos" "$r/"
[ ! -f "$vm/$nvram" ] || cp "$vm/$nvram" "$r/"
case $os in tos | mint) mkdir "$r/files" ;; esac
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
for f in "$here/../$os"/run-*.sh; do
    [ ! -f "$f" ] || cp "$f" "$r/"
done
for f in "$here/../$os"/run-*.cmd; do
    [ ! -f "$f" ] || sed 's/$/\r/' "$f" > "$r/$(basename "$f")"
done
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
chmod 644 "$r/$img.qcow2" "$r/tos306us.img"
[ ! -f "$r/$nvram" ] || chmod 644 "$r/$nvram"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
