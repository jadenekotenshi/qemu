#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a Solaris kit for the Ultra 5 (sun4u): the disk, run.sh, run.cmd, README.txt,
# the firmware and qemu-system-sparc64 for macOS, Linux and Windows.
# sol7, sol8, sol9, sol10: Solaris 7, 8, 9 and 10. VMDIR holds the disk sol7.qcow2,
# sol8.qcow2, sol9.qcow2 or sol10.qcow2, as the user's VM folders do.
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the zeroed
# free space.
# BINDIR is STAGE/sparc64 from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh sol7|sol8|sol9|sol10 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 sol7|sol8|sol9|sol10 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
case $os in
sol7|sol8|sol9|sol10) disk=$os.qcow2 ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
[ -f "$vm/$disk" ] || { echo "$0: no $vm/$disk" >&2; exit 1; }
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

qemu-img convert -O qcow2 "$vm/$disk" "$r/$disk"
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
# the Ultra 5 boots Sun's OpenBoot; -bios openbios-sparc64 starts LEMU's OpenBIOS, which
# runs the Rage Pro's FCode ROM
for f in ultra5-obp-3.31.bin openbios-sparc64 QEMU,m64B.bin; do
    cp "$top/pc-bios/$f" "$r/bin/share/qemu/"
    cp "$top/pc-bios/$f" "$r/bin/windows-x86_64/share/"
    cp "$top/pc-bios/$f" "$r/bin/windows-arm64/share/"
done
chmod 644 "$r/$disk"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
