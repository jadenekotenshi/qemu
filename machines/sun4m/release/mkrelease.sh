#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a SunOS, Solaris, OPENSTEP or NeXTSTEP kit: the disk, run.sh, run.cmd, README.txt, the firmware and
# qemu-system-sparc for macOS, Linux and Windows.
# sunos414: SunOS 4.1.4 on the SPARCstation 5; VMDIR holds the disk sunos414.img (qcow2).
# sol21 to sol26, sol7, sol8, sol9: Solaris on the SPARCstation 20; VMDIR holds the disk
# solN.qcow2 and the boot ROM's settings nvram.bin.
# os42, ns33: OPENSTEP 4.2 and NeXTSTEP 3.3 on the SPARCstation 20; VMDIR holds the same two.
# The pack converts the disk, which leaves its snapshots (savevm) out.
# BINDIR is STAGE/sparc from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.gz or .tar.lz.
# usage: mkrelease.sh sunos414|sol21|sol22|sol23|sol24|sol25|sol251|sol26|sol7|sol8|sol9|os42|ns33 VMDIR BINDIR OUT.tar.gz|OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 sunos414|sol21|sol22|sol23|sol24|sol25|sol251|sol26|sol7|sol8|sol9|os42|ns33 VMDIR BINDIR OUT.tar.gz|OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
os=$1 vm=$2 bin=$3 out=$4
case $os in
sunos414) img=$vm/sunos414.img ;;
sol2[1-6]|sol251|sol7|sol8|sol9|os42|ns33) img=$vm/$os.qcow2 ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
case $out in
*.tar.gz) name=$(basename "$out" .tar.gz) pack="gzip -9" check="gzip -t" ;;
*.tar.lz) name=$(basename "$out" .tar.lz) pack="plzip -9" check="lzip -t" ;;
*) echo "OUT must end in .tar.gz or .tar.lz" >&2; exit 1 ;;
esac
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps"

qemu-img convert -O qcow2 "$img" "$r/$os.qcow2"
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$here/../../../COPYING" "$here/../../../COPYING.LIB" "$r/bin/"
find "$here/../../../pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64; do
    cp -a "$bin/$p" "$r/bin/"
done
# the SPARCstation 5 boots OpenBIOS, which runs the frame buffer's FCode ROM; the
# SPARCstation 20 boots Sun's OpenBoot, which keeps its settings in nvram.bin and
# runs the cg3's FCode ROM for Solaris 2.1 to 2.3
case $os in
sunos414) fw="openbios-sparc32 QEMU,cgthree.bin QEMU,tcx.bin" ;;
sol21|sol22|sol23) fw="ss20-obp-2.25.bin QEMU,cgthree.bin"
   cp "$vm/nvram.bin" "$r/"
   chmod 644 "$r/nvram.bin" ;;
*) fw=ss20-obp-2.25.bin
   cp "$vm/nvram.bin" "$r/"
   chmod 644 "$r/nvram.bin" ;;
esac
for f in $fw; do
    cp "$here/../../../pc-bios/$f" "$r/bin/share/qemu/"
    cp "$here/../../../pc-bios/$f" "$r/bin/windows-x86_64/share/"
    cp "$here/../../../pc-bios/$f" "$r/bin/windows-arm64/share/"
done
chmod 644 "$r/$os.qcow2"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | $pack > "$out"
$check "$out"
