#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an NCR Tower kit: the disk, run.sh, run.cmd, README.txt and
# qemu-system-m68k for macOS, Linux and Windows.
# ncrunix301: NCR UNIX 3.01 on the Tower 1632. VMDIR holds the disk ncrunix301.img.
# ncrunixv3: NCR UNIX System V.3 on the Tower 32/200. VMDIR holds the disk
# ncrunixv3.img and NCR's installation tape, unixv3.tap.
# VMDIR is only read. The pack converts the disk to qcow2.
# BINDIR is STAGE/m68k from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh ncrunix301|ncrunixv3 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 ncrunix301|ncrunixv3 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3
case $os in
ncrunix301) kit=$here/../ncrunix301 disk=ncrunix301.img tape= ;;
ncrunixv3) kit=$here/../../ncr-tower32/ncrunixv3 disk=ncrunixv3.img tape=unixv3.tap ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in $disk $tape; do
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
chmod 644 "$r/$os.qcow2"
if [ -n "$tape" ]; then
    cp "$vm/$tape" "$r/"
    chmod 644 "$r/$tape"
fi
cp "$kit/run.sh" "$kit/README.txt" "$r/"
sed 's/$/\r/' "$kit/run.cmd" > "$r/run.cmd"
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
