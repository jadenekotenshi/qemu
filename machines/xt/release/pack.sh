#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an IBM PC or PC XT kit: the disk and firmware from VMDIR, run.sh, run.cmd
# and README.txt from ../GUEST, the binaries from BINDIR
# usage: pack.sh pcix10|qnx11|qnx12 VMDIR BINDIR OUT.tar.lz
#   VMDIR   holds disk/GUEST.qcow2 and fw/ibm-xebec-62x0822-1985.bin (the
#           IBM BIOS of the IBM/Xebec fixed disk adapter); qnx11: only
#           disk/qnx11.img, the boot floppy; it is only read
#   BINDIR  STAGE/i386 of ../../release/stage.sh
# pcix10 makes pcix10xt-lemu (PC/IX 1.0), qnx11 qnx11xt-lemu (the QNX 1.1
# demo floppy), qnx12 qnx12xt-lemu (QNX 1.2).
set -e
[ $# -eq 4 ] || { echo "usage: $0 pcix10|qnx11|qnx12 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
g=$1 vm=$2 bin=$3 share=
xebec=ibm-xebec-62x0822-1985.bin
# share: the folder of the LEMU serial gateway on COM2
case $g in
pcix10) k=pcix10xt-lemu disk=pcix10.qcow2 fw=$xebec share=share ;;
qnx11) k=qnx11xt-lemu disk=qnx11.img fw= ;;
qnx12) k=qnx12xt-lemu disk=qnx12.qcow2 fw=$xebec ;;
*) echo "$0: no guest $g" >&2; exit 1 ;;
esac
# isapc loads bios.bin; its -vga std (isa-vga) loads vgabios.bin
roms="bios.bin vgabios.bin kvmvapic.bin"
[ -f "$here/../$g/run.sh" ] || { echo "$0: no guest $g in $here/.." >&2; exit 1; }
for f in disk/$disk ${fw:+fw/$fw}; do
    [ -f "$vm/$f" ] || { echo "$0: no $vm/$f" >&2; exit 1; }
done
plats="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64"
for p in $plats; do
    [ -d "$bin/$p" ] || { echo "$0: no $bin/$p" >&2; exit 1; }
done
out=$(cd "$(dirname "$4")" && pwd)/$(basename "$4")
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$k
mkdir -p "$r/bin/share/qemu/keymaps" ${share:+"$r/share"}

case $disk in
*.qcow2) qemu-img convert -O qcow2 "$vm/disk/$disk" "$r/$disk" ;;
*) cp "$vm/disk/$disk" "$r/" ;;
esac
chmod 644 "$r/$disk"
if [ -n "$fw" ]; then
    mkdir -p "$r/fw"
    cp "$vm/fw/$fw" "$r/fw/"
    chmod 644 "$r"/fw/*
fi
cp "$here/../$g/run.sh" "$here/../$g/README.txt" "$r/"
sed 's/$/\r/' "$here/../$g/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
for x in $roms; do
    cp "$top/pc-bios/$x" "$r/bin/share/qemu/"
    cp "$top/pc-bios/$x" "$r/bin/windows-x86_64/share/"
    cp "$top/pc-bios/$x" "$r/bin/windows-arm64/share/"
done

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - $k | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
