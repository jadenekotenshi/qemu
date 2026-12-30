#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an ARM64 virt kit: the disk, the UEFI settings, run.sh, run.cmd, README.txt, the
# firmware and qemu-system-aarch64 for macOS, Linux and Windows.
# pixp: PiXP RC1 (Windows XP SP1 for ARM64); VMDIR holds pixp.qcow2 and efivars.fd.
# The pack converts the disk, which leaves its snapshots (savevm) out.
# BINDIR is STAGE/aarch64 from ../../release/stage.sh.
# usage: mkrelease.sh pixp VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 pixp VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3 out=$4
case $os in
pixp) name=pixp-arm64-lemu ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps"

qemu-img convert -O qcow2 "$vm/$os.qcow2" "$r/$os.qcow2"
cp "$vm/efivars.fd" "$r/"
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64; do
    cp -a "$bin/$p" "$r/bin/"
done
# the e1000e loads efi-e1000e.rom, ramfb vgabios-ramfb.bin
for f in efi-e1000e.rom vgabios-ramfb.bin; do
    cp "$top/pc-bios/$f" "$r/bin/share/qemu/"
    cp "$top/pc-bios/$f" "$r/bin/windows-x86_64/share/"
    cp "$top/pc-bios/$f" "$r/bin/windows-arm64/share/"
done
bunzip2 -c "$top/pc-bios/edk2-aarch64-code.fd.bz2" > "$r/bin/share/qemu/edk2-aarch64-code.fd"
chmod 644 "$r/$os.qcow2" "$r/efivars.fd"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - $name | plzip -9 > "$out"
lzip -t "$out"
