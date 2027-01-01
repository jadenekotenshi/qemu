#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Pack a PC kit: the disks and firmware from VMDIR, run.sh, run.cmd and
# README.txt from ../GUEST (ptx413: ../../sequent/ptx413), the binaries from
# BINDIR
# usage: pack.sh nt31|nt351|nt40|aix13|aix13tcf|dellunix|dellunix221|dellunix221apps|dellunix221ultimate|dgux|mpras|sinixz|unixware10|xenix234|ix20|isc22|isc30|isc40|isc41|icldrsnx|qnx215|qnx221|qnx425|vms923|sol7|sol8|sol9|sol10|sol11|ptx413|serenity|os42|ns33|xv6 VMDIR BINDIR OUT.tar.lz
#   VMDIR   holds disk/DISK.qcow2 for each disk of the guest (GUEST.qcow2;
#           aix13tcf: site1.qcow2 and site2.qcow2) and fw/928-n9.bin, for
#           nt351 also fw/bios-nt351.bin (dellunix: fw/s3t64vp.bin only, the
#           S3 Trio64V+ video BIOS; nt31: fw/bios-nt31.bin too; nt40: no fw/;
#           dgux: fw/NCR307-810.BIN only, and the DG/UX install CD's .iso;
#           sinixz, ns33: fw/aha1540b320_330.bin only; os42, unixware10, xenix234, ix20,
#           isc22, isc30, isc40, isc41, icldrsnx, qnx215, qnx221, qnx425, ptx413 and sol7 to sol11, mpras: no fw/; vms923: no fw/,
#           serenity: no fw/ (OVMF keeps no settings), xv6: no disk/ and no fw/,
#           but xv6.img, fs.img and LICENSE-xv6,
#           qnx425: also disk/node2.qcow2 to node4.qcow2, overlays of qnx425.qcow2,
#           and nvram.fd, the OVMF variables); it is only read
#   BINDIR  STAGE/i386 of ../../release/stage.sh (vms923, sol10, sol11, serenity, xv6: STAGE/x86_64)
# nt31 makes nt31x86-lemu, nt351 nt351x86-lemu, nt40 nt40x86-lemu, aix13 makes aix13ps2-lemu (AIX PS/2 1.3),
# aix13tcf makes aix13ps2-tcf-lemu (two AIX PS/2 1.3 VMs as a TCF cluster),
# dellunix makes dellunix22-lemu (Dell UNIX SVR4 Issue 2.2),
# dellunix221 makes dellunix221-vanilla-lemu (Dell UNIX SVR4 Issue 2.2.1 with
# the 2026 drivers), dellunix221apps dellunix221-apps-lemu (the same with the
# apps of dellunix22-lemu); both take disk/dellunix221.qcow2 and fw/s3t64vp.bin,
# dellunix221ultimate makes dellunix221-ultimate-lemu (the full installer of
# the Dell OptiPlex 160 port on its hardware: q35, AHCI, BCM5784, HD audio;
# disk/dellunix221.qcow2, no fw/),
# dgux makes dgux420x86-lemu (DG/UX R4.20MU07 for Intel),
# mpras makes mpras30205x86-lemu (NCR UNIX SVR4 MP-RAS 3.02.05),
# sinixz makes sinixz542-lemu (SINIX-Z 5.42 B20),
# unixware10 makes unixware10x86-lemu (UnixWare 1.0 Personal Edition),
# xenix234 makes xenix234x86-lemu (SCO XENIX System V 386 2.3.4, isapc),
# ix20 makes 386ix20x86-lemu (INTERACTIVE 386/ix 2.0, isapc),
# isc22 makes isc22x86-lemu (INTERACTIVE UNIX 2.2, isapc),
# isc30 makes isc30x86-lemu (INTERACTIVE UNIX 3.0, isapc),
# isc40 makes isc40x86-lemu (INTERACTIVE UNIX 4.0, isapc),
# isc41 makes isc41x86-lemu (INTERACTIVE UNIX 4.1, isapc),
# icldrsnx makes icldrsnx77x86-lemu (ICL DRS/NX V7L7, SVR4.2, isapc),
# qnx215 makes qnx215x86-lemu (QNX 2.15C),
# qnx221 makes qnx221x86-lemu (QNX 2.21 with QNX Windows, 8514/A),
# qnx425 makes qnx425x86-lemu (QNX 4.25 with Photon 1.14, VMware SVGA),
# vms923 makes vms923x86-lemu (OpenVMS x86-64 V9.2-3, q35, UEFI; a private
# kit, not for osarchive: VSI software and community licences),
# sol7, sol8, sol9 make sol7-x86-lemu, sol8-x86-lemu, sol9-x86-lemu (Solaris 7,
# 8, 9 for x86, 32-bit), sol10 makes sol10-x86-lemu (Solaris 10, 64-bit),
# sol11 makes sol11-x86-lemu (Solaris 11.4, q35),
# ptx413 makes dynixptx413x86-lemu (Sequent DYNIX/ptx V4.1.3, sequent-symmetry).
# serenity makes serenityos-x86_64-lemu (SerenityOS git master, i440fx, UEFI).
# os42 makes openstep42x86-lemu (OPENSTEP 4.2 for Intel), ns33 nextstep33x86-lemu
# (NeXTSTEP 3.3 for Intel).
# xv6 makes xv6-x86_64-lemu (MIT's teaching Unix, the 64-bit PC port).
set -e
[ $# -eq 4 ] || { echo "usage: $0 nt31|nt351|nt40|aix13|aix13tcf|dellunix|dellunix221|dellunix221apps|dellunix221ultimate|dgux|mpras|sinixz|unixware10|xenix234|ix20|isc22|isc30|isc40|isc41|icldrsnx|qnx215|qnx221|qnx425|vms923|sol7|sol8|sol9|sol10|sol11|ptx413|serenity|os42|ns33|xv6 VMDIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
g=$1 vm=$2 bin=$3 files= bz2= src=$here/../$1 more=
# disks: VMDIR/disk/DISK.qcow2 each; fw: files from VMDIR/fw;
# roms: files from pc-bios that QEMU looks up by name;
# files: from VMDIR into the kit's folder;
# src: the folder with run.sh, run.cmd, README.txt and the files in more
case $g in
nt31) k=nt31x86-lemu disks=nt31 fw="bios-nt31.bin 928-n9.bin" roms= ;;
nt351) k=nt351x86-lemu disks=nt351 fw="bios-nt351.bin 928-n9.bin" roms= ;;
nt40) k=nt40x86-lemu disks=nt40 fw= roms="bios-256k.bin vgabios-cirrus.bin efi-pcnet.rom" ;;
aix13) k=aix13ps2-lemu disks=aix13 fw=928-n9.bin roms=bios-256k.bin ;;
aix13tcf) k=aix13ps2-tcf-lemu disks="site1 site2" fw=928-n9.bin roms=bios-256k.bin ;;
dellunix) k=dellunix22-lemu disks=dellunix fw=s3t64vp.bin roms=bios-256k.bin ;;
# the PCnet loads efi-pcnet.rom
dellunix221) k=dellunix221-vanilla-lemu disks=dellunix221 fw=s3t64vp.bin roms="bios-256k.bin efi-pcnet.rom" ;;
dellunix221apps) k=dellunix221-apps-lemu disks=dellunix221 fw=s3t64vp.bin roms="bios-256k.bin efi-pcnet.rom" ;;
# std VGA loads vgabios-stdvga.bin; the BCM5784 has no ROM
dellunix221ultimate) k=dellunix221-ultimate-lemu disks=dellunix221 fw= roms="bios-256k.bin vgabios-stdvga.bin" ;;
dgux) k=dgux420x86-lemu disks=dgux fw=NCR307-810.BIN roms="bios-256k.bin vgabios-cirrus.bin"
    files=068-600216-07__DG-UX_with_X_Intel_R4.20-R4.20MU07__1995-1999.iso ;;
# the e1000 loads efi-e1000.rom
mpras) k=mpras30205x86-lemu disks=mpras fw= roms="bios-256k.bin vgabios-stdvga.bin efi-e1000.rom" ;;
sinixz) k=sinixz542-lemu disks=sinixz fw=aha1540b320_330.bin roms="bios-256k.bin vgabios-cirrus.bin" ;;
unixware10) k=unixware10x86-lemu disks=unixware10 fw= roms="bios-256k.bin vgabios-stdvga.bin" ;;
# isapc loads bios.bin; its ISA VGAs load vgabios-cirrus.bin and vgabios.bin
xenix234) k=xenix234x86-lemu disks=xenix234 fw= roms="bios.bin vgabios-cirrus.bin vgabios.bin" ;;
ix20) k=386ix20x86-lemu disks=ix20 fw= roms="bios.bin vgabios.bin" ;;
# et3000 loads vgabios.bin; laserview and wd8003 have no ROM
isc22) k=isc22x86-lemu disks=isc22 fw= roms="bios.bin vgabios.bin" ;;
isc30) k=isc30x86-lemu disks=isc30 fw= roms="bios.bin vgabios.bin" ;;
isc40) k=isc40x86-lemu disks=isc40 fw= roms="bios.bin vgabios.bin" ;;
isc41) k=isc41x86-lemu disks=isc41 fw= roms="bios.bin vgabios.bin" ;;
# isapc loads bios.bin, the ET4000 vgabios.bin; aha154x and wd8003 have no ROM
icldrsnx) k=icldrsnx77x86-lemu disks=icldrsnx fw= roms="bios.bin vgabios.bin" ;;
qnx215) k=qnx215x86-lemu disks=qnx215 fw= roms="bios-256k.bin vgabios-stdvga.bin" ;;
# ibm8514 loads vgabios.bin
qnx221) k=qnx221x86-lemu disks=qnx221 fw= roms="bios-256k.bin vgabios.bin" ;;
# the VMware SVGA loads vgabios-vmware.bin, the PCnet efi-pcnet.rom
# ovl: overlays of the first disk, copied as they are (backing file qnx425.qcow2)
qnx425) k=qnx425x86-lemu disks=qnx425 fw= roms="bios-256k.bin vgabios-vmware.bin efi-pcnet.rom"
    ovl="node2 node3 node4" more=cluster.sh cmds=cluster.cmd ;;
# q35 with OVMF: the e1000 loads efi-e1000.rom, the standard VGA
# vgabios-stdvga.bin; bz2: firmware unpacked from pc-bios/NAME.bz2
vms923) k=vms923x86-lemu disks=vms923 fw= roms="efi-e1000.rom vgabios-stdvga.bin"
    bz2=edk2-x86_64-code.fd files=nvram.fd ;;
# the 82557 (i82557b) loads pxe-eepro100.rom
sol7|sol8|sol9) k=$g-x86-lemu disks=$g fw= roms="bios-256k.bin vgabios-cirrus.bin pxe-eepro100.rom" ;;
sol10) k=sol10-x86-lemu disks=sol10 fw= roms="bios-256k.bin vgabios-stdvga.bin efi-e1000.rom" ;;
sol11) k=sol11-x86-lemu disks=sol11 fw= roms="bios-256k.bin vgabios-stdvga.bin efi-e1000.rom" ;;
# sequent-symmetry has no firmware and no VGA
ptx413) k=dynixptx413x86-lemu disks=dynixptx fw= roms=
    src=$here/../../sequent/ptx413 more="desktop.sh gcc-2.95.3-ptx4.diff" ;;
# i440fx with OVMF: the e1000 loads efi-e1000.rom; virtio-gpu-pci, nvme and
# the HDA have no ROM (-vga none)
serenity) k=serenityos-x86_64-lemu disks=serenity fw= roms=efi-e1000.rom
    bz2=edk2-x86_64-code.fd ;;
# the standard VGA loads vgabios-stdvga.bin, the 82557 (i82557b) pxe-eepro100.rom
os42) k=openstep42x86-lemu disks=os42 fw= roms="bios-256k.bin vgabios-stdvga.bin pxe-eepro100.rom" ;;
# the ET4000 loads vgabios.bin; am79c965 has no ROM
ns33) k=nextstep33x86-lemu disks=ns33 fw=aha1540b320_330.bin roms="bios-256k.bin vgabios.bin" ;;
# raw images: a user can put those of their own make in their place
xv6) k=xv6-x86_64-lemu disks= fw= roms="bios-256k.bin vgabios-stdvga.bin"
    files="xv6.img fs.img LICENSE-xv6" ;;
*) echo "$0: no guest $g" >&2; exit 1 ;;
esac
[ -f "$src/run.sh" ] || { echo "$0: no $src/run.sh" >&2; exit 1; }
for f in $(for x in $disks $ovl; do echo disk/$x.qcow2; done) \
         $(for x in $fw; do echo fw/$x; done) $files; do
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
mkdir -p "$r/bin/share/qemu/keymaps"

for x in $disks; do
    qemu-img convert -O qcow2 "$vm/disk/$x.qcow2" "$r/$x.qcow2"
    chmod 644 "$r/$x.qcow2"
done
if [ -n "$fw" ]; then
    mkdir -p "$r/fw"
    for x in $fw; do cp "$vm/fw/$x" "$r/fw/"; done
    chmod 644 "$r"/fw/*
fi
for x in $ovl; do cp "$vm/disk/$x.qcow2" "$r/"; chmod 644 "$r/$x.qcow2"; done
for x in $files; do cp "$vm/$x" "$r/"; chmod 644 "$r/$x"; done
cp "$src/run.sh" "$src/README.txt" "$r/"
for x in $more; do cp "$src/$x" "$r/"; done
for x in run.cmd $cmds; do sed 's/$/\r/' "$src/$x" > "$r/$x"; done
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
# the PC loads kvmvapic.bin, the option ROM for the CPU's local APIC
for x in kvmvapic.bin $roms; do
    cp "$top/pc-bios/$x" "$r/bin/share/qemu/"
    cp "$top/pc-bios/$x" "$r/bin/windows-x86_64/share/"
    cp "$top/pc-bios/$x" "$r/bin/windows-arm64/share/"
done
for x in $bz2; do
    bunzip2 -c "$top/pc-bios/$x.bz2" > "$r/bin/share/qemu/$x"
done

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - $k | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
