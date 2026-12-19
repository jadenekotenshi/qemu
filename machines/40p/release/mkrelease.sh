#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -e
[ $# -eq 4 ] || { echo "usage: $0 nt|nt351|os2|os2beta1|solaris|aix41|aix43|aix51 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
os=$1 vm=$2 bin=$3 out=$4
case $os in
nt) name=nt40powerpc-lemu disk=nt40 nvram=nvram.bin ;;
nt351) name=nt351powerpc-lemu disk=nt351 nvram=nvram.bin ;;
os2) name=os2powerpc-lemu disk=os2 nvram=nvram-os2.bin ;;
os2beta1) name=os2powerpc-beta1-lemu disk=os2beta1 nvram=nvram.bin ;;
solaris) name=sol251powerpc-lemu disk=sol251 nvram=nvram-sol.bin ;;
aix41) name=aix415rs6k-lemu disk=aix415 nvram=nvram.bin ;;
aix43) name=aix433rs6k-lemu disk=aix433 nvram=nvram43.bin ;;
aix51) name=aix51rs6k-lemu disk=aix51 nvram=nvram.bin ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
img=$vm/disk/$disk.qcow2 fw=$vm/fw
# the AIX VM directories keep their disks at the top, AIX 4 its firmware too, AIX 5.1 in media/
case $os in
aix41) img=$vm/aix415.qcow2 fw=$vm ;;
aix43) img=$vm/aix433-gfx.qcow2 fw=$vm ;;
aix51) img=$vm/aix51.qcow2 fw=$vm/media ;;
esac
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps" "$r/fw"

# the OS/2 Beta 1 kit has no pre-installed disk: the user installs from the
# bundled CD on the first run, so there is no disk image to convert
[ $os = os2beta1 ] || qemu-img convert -O qcow2 "$img" "$r/$disk.qcow2"
cp "$vm/$nvram" "$r/nvram.bin"
cp "$fw/P12H0456.IMG" "$r/fw/"
case $os in nt|aix*) cp "$fw/gxt110p.bin" "$r/fw/" ;; esac
[ $os = os2 ] && cp "$vm/disk/os2ppc.iso" "$r/"
[ $os = os2beta1 ] && cp "$vm/disk/os2-ppc-b1-cd1-os.iso" "$r/"
for f in "$here/../$os"/*; do
    case $f in
    *.cmd) sed 's/$/\r/' "$f" > "$r/${f##*/}" ;;
    *) cp "$f" "$r/" ;;
    esac
done
cp "$here/../../../COPYING" "$here/../../../COPYING.LIB" "$r/bin/"
find "$here/../../../pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64; do
    cp -a "$bin/$p" "$r/bin/"
done
if [ $os != nt ] && [ $os != nt351 ]; then
    cp "$here/../../../pc-bios/efi-pcnet.rom" "$r/bin/share/qemu/"
    cp "$here/../../../pc-bios/efi-pcnet.rom" "$r/bin/windows-x86_64/share/"
    cp "$here/../../../pc-bios/efi-pcnet.rom" "$r/bin/windows-arm64/share/"
fi
# os2beta1 has no disk image in the kit (see the qemu-img convert above),
# so there is no *.qcow2 to chmod for it
[ $os = os2beta1 ] || chmod 644 "$r"/*.qcow2
chmod 644 "$r/nvram.bin" "$r"/fw/*

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - $name | plzip -9 > "$out"
lzip -t "$out"
