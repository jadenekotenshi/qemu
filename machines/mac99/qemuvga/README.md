# qemu_vga.ndrv: a Mac OS 9 screen that takes the window's size

`pc-bios/qemu_vga.ndrv` is the Mac OS 8/9 driver of QEMU's VGA on mac99:
QemuMacDrivers (`roms/QemuMacDrivers`) with
[lemu-resize.diff](lemu-resize.diff). With `-device VGA,resize=on`
the Mac OS screen takes the size of the host window, as the LEMU NuBus
card does on the q800 (`hw/display/nubus-lemufb.c`). Without it the
driver works as before.

- The VGA (`hw/display/vga-pci.c`) gets the window's size from QEMU
  (ui_info), and the host window can be resized. Registers at 0x700 of
  its MMIO BAR, little endian: 0x0 `'LRSZ'`, 0x4 a count of the window's
  sizes, 0x8 the size (width << 16 | height). The driver writes 0x8 when
  a mode is chosen in Monitors: the window follows the screen.
- The driver has two more modes, the window modes, after the list's.
  LEMU Resize ([machines/q800/lemuresize](../../q800/lemuresize/README.md),
  a 68k program, in the Extensions folder) asks the driver twice a
  second with Status 0x4C52 ('LR'). If the window has another size than
  the screen, the window mode not in use gets it, and LEMU Resize
  switches to it with the Display Manager. Two modes, so that a switch is
  always to another mode id. Monitors lists a window mode only while it
  is in use or offered.
- The depth stays: a window too large for the VRAM (`vgamem_mb`, 16 MB)
  at that depth gets the largest screen of its shape that fits.
- `qom-set DEVICE window 1280x800` does what a host window of that size
  does: for tests without a window.
- Tested with Mac OS 9.2.2 (Power MachTen kit, `machines/mac99/machten414`).

## Build

    git submodule update --init roms/QemuMacDrivers
    sh machines/mac99/qemuvga/build.sh CINCLUDES

It builds in Docker with Retro68 (`ghcr.io/autc04/retro68`) and writes
`pc-bios/qemu_vga.ndrv`. CINCLUDES is the folder of Apple's Universal
Interfaces 3.4 C headers (MPW 3.5, `Interfaces&Libraries:Interfaces:CIncludes`),
which LEMU does not have. build.sh changes a copy of them for GCC:
`#pragma options align=mac68k` becomes `#pragma pack(push, 2)` (without
it the driver's records get GCC's layout and Mac OS does not start), and
`#cpu(powerpc)` and `#system(macos)` become 1.

The patch also fixes what GCC rejects: missing return values and a
`static`/`extern` mismatch.
