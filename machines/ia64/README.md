# Itanium (IA-64)

`qemu-system-ia64` runs Itanium guests. The target, the machines and the
EFI firmware come from github.com/syunnPC/qemu-system-ia64.

| Guest | Machine | Folder |
|---|---|---|
| HP-UX 11.31 | `hp-rx2660` | `hpux1131` |
| OpenVMS 8.4 | `hp-rx2660` | `vms84` |
| Windows Server 2003 SP1 | `itanium2-vpc` | `w2k3` |
| AIX 5.1 | `hp-i2000,firmware-base=auto` | `aix51` |

Each folder has a `run.sh` for a ready-to-run disk next to it.
`release/mkrelease.sh` packs a folder into a kit: see `../release/README.md`.

- Give each VM its own NVRAM file: `-M hp-rx2660,nvram=nvram.bin`. Without
  `nvram=`, the boot options an installed system adds are lost when QEMU
  exits.
- With `-vga none`, the HP-UX and OpenVMS consoles are on the serial port.
- Windows Server 2003 runs only on `itanium2-vpc`: it has no driver for the
  rx2660's SAS controller.
- AIX 5.1 has no driver for the i2000's network card.

## Firmware

`pc-bios/ia64-firmware.bin` is built from `roms/ia64-firmware` with
`build-firmware.sh` (Docker). It has no HP or Intel code.
