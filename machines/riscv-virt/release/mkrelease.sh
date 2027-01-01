#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a RISC-V virt kit: the kernels and disks, the run scripts, README.txt, the
# firmware and qemu-system-riscv64 for macOS, Linux and Windows.
# xv6: VMDIR holds kernel, fs.img (TCP/IP, screen, Archaic), kernel-mit, fs-mit.img (MIT's
# own) and LICENSE-xv6. It is only read.
# BINDIR is STAGE/riscv64 from ../../release/stage.sh.
# usage: mkrelease.sh xv6 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 xv6 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3 out=$4
case $os in
xv6) name=xv6-riscv64-lemu files="kernel fs.img kernel-mit fs-mit.img LICENSE-xv6" ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in $files; do
    [ -f "$vm/$f" ] || { echo "$0: no $vm/$f" >&2; exit 1; }
done
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps"

for f in $files; do cp "$vm/$f" "$r/"; chmod 644 "$r/$f"; done
cp "$here/../$os"/run*.sh "$here/../$os/README.txt" "$r/"
for f in "$here/../$os"/run*.cmd; do sed 's/$/\r/' "$f" > "$r/${f##*/}"; done
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64; do
    cp -a "$bin/$p" "$r/bin/"
done
# ramfb loads vgabios-ramfb.bin
cp "$top/pc-bios/vgabios-ramfb.bin" "$r/bin/share/qemu/"
cp "$top/pc-bios/vgabios-ramfb.bin" "$r/bin/windows-x86_64/share/"
cp "$top/pc-bios/vgabios-ramfb.bin" "$r/bin/windows-arm64/share/"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - $name | plzip -9 > "$out"
lzip -t "$out"
