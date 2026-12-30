# ARM64 virt

`qemu-system-aarch64 -M virt` runs ARM64 guests. On an Apple Silicon Mac they
run on the Mac's own CPU (`-accel hvf`).

| Guest | Folder |
|---|---|
| PiXP RC1 (Windows XP SP1 for ARM64) | `pixp` |

Each folder has a `run.sh` for a ready-to-run disk next to it.
`release/mkrelease.sh` packs a folder into a kit: see `../release/README.md`.

## PiXP

[PiXP](https://github.com/danifunker/PiXPSP1) comes as an SD card image for the
Raspberry Pi, which also boots with UEFI. To install it:

    qemu-img convert -O qcow2 pixp64-setup.img pixp.qcow2
    qemu-img resize pixp.qcow2 32G
    bunzip2 -c ../../../pc-bios/edk2-aarch64-vars.fd.bz2 > efivars.fd

Then start `run.sh`. In Setup, choose the unpartitioned space and NTFS (Quick).
Keep the first partition: XP starts from it.

- HVF needs `-accel hvf,kernel-irqchip=off -M virt,gic-version=2`. With the
  GICv3 of Hypervisor.framework (the default), QEMU stops when XP reads the
  redistributor: `Assertion failed: (isv)` in `target/arm/hvf/hvf.c`. With
  QEMU's own GICv3 (`kernel-irqchip=off,gic-version=3`) the loader hangs with
  one CPU at 100%. TCG runs with either GIC.
- XP has drivers for NVMe, e1000e, xHCI, Intel HD audio and ramfb only.
