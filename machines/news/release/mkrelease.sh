#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a Sony NEWS kit: the disk, the ROMs, run.sh, run.cmd, README.txt and
# qemu-system-m68k or qemu-system-mips64 for macOS, Linux and Windows.
# The kits are the folders ../newsos*: 3.2 on the PWS-1560, 3.3 on the NWS-1580, 4.1C on
# the NWS-1250, 4.1R, 5.0.1U and 5.0.2U on the NWS-3260, 4.2.1R on the NWS-5000X and
# 6.1.2 on the NWS-4000.
# VMDIR holds the disk KIT.img and the ROM files that MAME's zip of the machine has. The
# NWS-4000 has no ROM files: its monitor comes from pc-bios.
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the zeroed
# free space.
# BINDIR is the OUT of ../../release/buildall.sh, or STAGE/mips from stage.sh: the six
# platform folders. Only the binary of the kit and its libraries go into the kit.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh KIT VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 KIT VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
case $os in
newsos32|newsos33) q=qemu-system-m68k roms="aa1.ic14 aa2.ic15 pws-1500__ver_1.3__8906.bin" ;;
newsos41c) q=qemu-system-m68k roms="mb834200b_u44.bin mb834200b_u45.bin nws1200_9006_am27c1024.bin" ;;
newsos41r|newsos501|newsos502)
    q=qemu-system-mips64 roms="051_aa.ic109 052_aa.ic110 mpu-16__ver.2.0a__1990_sony.ic64" ;;
newsos421) q=qemu-system-mips64 roms=mpu-33__ver3.201__1994_sony.rom ;;
newsos612) q=qemu-system-mips64 roms= ;;
*) echo "unknown kit: $os" >&2; exit 1 ;;
esac
for f in $os.img $roms; do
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

qemu-img convert -O qcow2 "$vm/$os.img" "$r/$os.qcow2"
for f in $roms; do
    cp "$vm/$f" "$r/rom/"
done
[ -n "$roms" ] || cp "$top/pc-bios/nws4000-monitor.bin" "$r/rom/"
chmod 644 "$r/$os.qcow2" "$r/rom"/*
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
# as stage.sh does: the binary and lib/ (macOS, Linux), or the .exe, the DLLs and
# share/ (Windows)
for p in $plats; do
    mkdir -p "$r/bin/$p"
    for f in "$bin/$p"/*; do
        case ${f##*/} in
        $q|$q.exe) ;;
        qemu-system-*) continue ;;
        esac
        cp -a "$f" "$r/bin/$p/"
    done
    [ -f "$r/bin/$p/$q" ] || [ -f "$r/bin/$p/$q.exe" ] || { echo "$0: no $q in $bin/$p" >&2; exit 1; }
done

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
