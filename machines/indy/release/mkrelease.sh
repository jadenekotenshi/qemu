#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an Indy kit: the disk, the NVRAM and the PROM, run.sh, run.cmd, README.txt and
# qemu-system-mips64 for macOS, Linux and Windows.
# irix53: IRIX 5.3 with its 3D programs. irix65: IRIX 6.5.22. VMDIR holds the disk
# (irix53.raw or irix65.raw), the NVRAM nvram.bin and SGI's PROM ip24prom.bin.
# VMDIR is only read. The pack converts the disk to qcow2, which leaves out the zeroed
# free space.
# BINDIR is STAGE/mips from ../../release/stage.sh, or the OUT of buildall.sh: the six
# platform folders. Only qemu-system-mips64 and its libraries go into the kit.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# usage: mkrelease.sh irix53|irix65 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 irix53|irix65 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 vm=$2 bin=$3 q=qemu-system-mips64
case $os in
irix53|irix65) ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in $os.raw nvram.bin ip24prom.bin; do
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

qemu-img convert -O qcow2 "$vm/$os.raw" "$r/$os.qcow2"
cp "$vm/nvram.bin" "$vm/ip24prom.bin" "$r/"
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
# the device models come from IRIS: its licence goes with the binaries
sed -n '/^ \* Copyright.*Dominik Behr/,/^ \*\//p' "$top/hw/mips/sgi_hpc3.c" |
    sed -e '/SPDX/d' -e '/^ \*\//d' -e 's/^ \* \{0,1\}//' > "$r/bin/LICENSE-IRIS.txt"
grep -q 'POSSIBILITY OF SUCH DAMAGE' "$r/bin/LICENSE-IRIS.txt"
cp "$here/../hostgl/LICENSE" "$r/bin/LICENSE-iris-guest-tools.txt"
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
chmod 644 "$r/$os.qcow2" "$r/nvram.bin" "$r/ip24prom.bin"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
