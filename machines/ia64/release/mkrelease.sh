#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack an Itanium kit: the disk, nvram.bin, run.sh, run.cmd, README.txt, the
# firmware and qemu-system-ia64 for macOS, Linux and Windows.
# hpux1131: HP-UX 11.31 on the HP rx2660; VMDIR holds hpux1131.qcow2 and nvram.bin.
# vms84: OpenVMS 8.4 on the HP rx2660; VMDIR holds vms84.qcow2 and nvram.bin.
# w2k3: Windows Server 2003 SP1 on itanium2-vpc; VMDIR holds w2k3.qcow2 and nvram.bin.
# aix51: AIX 5.1 on the HP i2000; VMDIR holds aix51.qcow2 and nvram.bin.
# nvram.bin holds the EFI boot options of the installed system.
# The pack converts the disk, which leaves its snapshots (savevm) out.
# BINDIR is STAGE/ia64 from ../../release/stage.sh.
# usage: mkrelease.sh hpux1131|vms84|w2k3|aix51 VMDIR BINDIR OUT.tar.lz
set -e
[ $# -eq 4 ] || { echo "usage: $0 hpux1131|vms84|w2k3|aix51 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
os=$1 vm=$2 bin=$3 out=$4
# LEMU's own EFI firmware, built from roms/ia64-firmware (no HP or Intel code);
# the rx2660 with its ES1000 (HP-UX) loads the ATI VGA ROM; itanium2-vpc
# loads it and the e1000 ROM
fw=ia64-firmware.bin
case $os in
hpux1131) name=hpux11v3rx2660-lemu fw="ia64-firmware.bin vgabios-ati.bin" ;;
vms84) name=vms84rx2660-lemu ;;
w2k3) name=w2k3ia64-lemu fw="ia64-firmware.bin vgabios-ati.bin efi-e1000.rom" ;;
aix51) name=aix51i2000-lemu ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps"

qemu-img convert -O qcow2 "$vm/$os.qcow2" "$r/$os.qcow2"
cp "$vm/nvram.bin" "$r/"
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$here/../../../COPYING" "$here/../../../COPYING.LIB" "$r/bin/"
find "$here/../../../pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in macos-arm64 linux-x86_64 linux-aarch64 windows-x86_64; do
    cp -a "$bin/$p" "$r/bin/"
done
for f in $fw; do
    cp "$here/../../../pc-bios/$f" "$r/bin/share/qemu/"
    cp "$here/../../../pc-bios/$f" "$r/bin/windows-x86_64/share/"
done
chmod 644 "$r/$os.qcow2" "$r/nvram.bin"

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - $name | plzip -9 > "$out"
lzip -t "$out"
