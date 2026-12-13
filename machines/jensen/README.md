# DEC Jensen (DECpc AXP 150, DEC 2000)

`-M jensen` is DEC's first Alpha PC: an EV4 CPU, EISA, the 82357
interrupt and DMA controller, an Adaptec AHA-1742 SCSI adapter, an
S3 86C928 video card with a Bt485 RAMDAC and, if you add it, a DEC DE422
network card. It runs the DEC V2.2 firmware
(ARC 4.31 and the SRM console), Windows NT 3.1, 3.51 and 4.0 for Alpha,
OpenVMS AXP V1.5-1H1 and DEC OSF/1 V2.0 and V3.0. Windows 2000 dropped
the Jensen.

| Folder | What |
|---|---|
| `nt31/` | run.sh, run.cmd and README.txt of the nt31axp-lemu kit |
| `nt351/` | the same for the nt351axp-lemu kit |
| `nt40/` | the same for the nt40axp-lemu kit |
| `vms15/` | the same for the vms15axp-lemu kit (OpenVMS) |
| `osf20/` | the same for the osf20axp-lemu kit (DEC OSF/1 V2.0) |
| `osf30/` | the same for the osf30axp-lemu kit (DEC OSF/1 V3.0) |
| `release/` | build, check and pack the kits |

## Machine options

| Option | What it does |
|---|---|
| `s3-928=on` | the S3 86C928 card instead of plain VGA |
| `qvision=on` | the Compaq QVision 1024/E card instead (see below); not with `s3-928`. `qvision=1024` is the same, `qvision=1280` the QVision 1280/E |
| `qvision-romfile=qv1280.bin` | the QVision's own option ROM instead of the plain VGA BIOS (see below) |
| `qvision-slot=1` | the QVision's EISA slot, 1 (default) to 6 |
| `mach32=on` | an ATI Mach32 ISA card instead (see below); one VGA card only |
| `s3-vram-mb=4` | S3 video memory, 2 (default) or 4 MB; 1280x1024 with 65536 colours needs 4 |
| `s3-romfile=fw/9gxe-dec.bin` | the card's video BIOS: the first 32 KB of the DEC #9GXE EPROM (DEC part 30-41800-01, BIOS 1.15.15s). It has no 1280x1024 mode with 65536 colours, so NT 3.51 and 4.0 run 1280x1024 with 256 colours |
| `rtc-ram-file=rtc.bin` | keeps the 66 bytes of battery-backed RAM in a file |
| `keyboard-locked=on` | the front panel key lock |
| `nt-idle=off` | let NT's idle loop spin; by default QEMU halts the CPU while NT is idle, so an idle VM uses about 2% of a host core |
| `osf-idle=off` | the same for DEC OSF/1's idle loop |
| `board-id=off` | no system board EISA ID at port 0xc80; OpenVMS needs it off, else it reads slot 0's configuration and crashes (INVEXCEPTN) |

## Files

- `feprom0.bin`, `feprom1.bin`: the two 1 MB flash chips,
  `-drive if=pflash,index=0` and `index=1`. feprom0 is the V2.2 firmware
  (`fw/jensen-v2.2.bin`); the firmware keeps its settings in feprom1.
- `rtc.bin`: see `rtc-ram-file`.

## Notes

- The firmware rejects current years, so `run.sh` starts the clock 28
  years back.
- At every start the firmware warns that NVRAM boot selections are
  inconsistent. The warning is harmless.
- NT 3.1 keeps the screen blank from the boot until the desktop.
- NT 4.0 SP6a needs AMASK to copy Rb to Rc on the EV4 (commit 775c830bee,
  first made on the jensen branch). Without it Explorer dies with an
  illegal instruction.
- The jensen and es40 machines turn on four switches that keep other
  machines unchanged: `edge-irq-withdrawal` and `ltim-supported=off` on
  the 8259, `pf-without-pie` on the RTC and `selftest-reply-first` on the
  i8042.
- The RTC's periodic interrupt is the clock tick of NT (128 a second) and
  VMS (1024 a second). On macOS QEMU's main loop waits in whole
  milliseconds, and two ticks that come before the guest answers the first
  reach it as one: VMS's clock ran 24% slow. The jensen machine therefore
  uses the RTC's `slew` lost tick policy, which gives such ticks again, up
  to a quarter second of them. `-global mc146818rtc.lost_tick_policy=discard`
  turns it off.

## OpenVMS

OpenVMS AXP V1.5-1H1 boots from the SRM console (`b dka0`). It needs:

- `-M jensen,board-id=off`.
- On the AHA-1742 disk: `quirk_mode_page_rw_error_vms=on` and
  `quirk_mode_page_format_device=on`.
- On the CD (an RRD42): `physical_block_size=512`,
  `quirk_mode_page_set_block_size=on`, `quirk_mode_sense_rom_use_dbd=on`,
  `quirk_mode_page_rw_error_vms=on`, `quirk_mode_sense_rom_wp=on`,
  `scsi_version=2`, `vendor=DEC`, `product='RRD42   (C) DEC'`, `ver=4.5d`.
- The SRM console moves the RTC's year from the ARC count (from 1980) to the
  VMS one (from 1900) at power-on. The jensen machine starts the RTC in
  binary mode, as the firmware leaves it. In BCD the console read 1998 as
  2004, wrote year 4, and VMS asked for the date and time at every start.
- VMS's network card is the DE422 (`ERA0`, see below). With the card
  but without its EISA configuration, VMS hangs at boot.

## Network: DE422

`-device jensen-de422,netdev=n0` adds a DEC DE422-SA EtherWORKS EISA
card: an Am7990 LANCE with 64 KB of memory on the card. It sits in EISA
slot 5 (`slot=1` to `6`) and takes `mac=` like any NIC. The firmware's
power-up test checks it: `NI OK 52-54-00-12-34-56 DE422`. The card's
128 KB mode is not there; OpenVMS does not use it.

The EISA configuration must list the card before a system uses it. The
ECU floppy `ecu18nt.img` (ECU V1.8) has its file, `!DEC4220.CFG`:

1. Start with the floppy and without a boot disk, so the console stops
   at `>>>` (Ctrl-C does not stop the autoboot).
2. Type `runecu`. On a new feprom1 it opens the ARC setup menu first and
   wants the yellow items done in order: set the default environment
   variables, then the default configuration. Reset, then `runecu` again.
3. In the ECU, step 2 shows the card in slot 5. Keep its defaults
   (IRQ 5, memory D0000, 64 KB), then save and exit.

The configuration is kept in feprom1.

## Graphics: QVision 1024/E and 1280/E

`-M jensen,qvision=on` puts a Compaq QVision 1024/E (EISA ID CPQ3011,
Triton ASIC, 1 MB) in EISA slot 1: a VGA with a 1024x768 mode at 8 bits
per pixel, a linear frame buffer, a BitBLT and line engine and a Bt484
RAMDAC with a hardware cursor. It is the only card that DEC OSF/1 V2.0
and V3.0 drive on the Jensen, at 1024x768 only. The firmware runs the
plain VGA BIOS (`vgabios.bin`) for it: the Cirrus BIOS sets no mode on
a chip that is not a Cirrus, and the ECU then hangs with the screen
unchanged.

The EISA configuration must list the card. The ECU floppy has its file,
`ACPQ3011.CFG`: in `runecu` the ECU finds "COMPAQ QVision 1024/E Video
Controller for Alpha AXP" in slot 1. Set its video interrupt to
Disabled and keep the frame buffer at 4M. After the save the firmware
asks for a power cycle: quit QEMU and start it again.

`qvision=1280` puts a QVision 1280/E there instead (EISA ID CPQ3112,
Orion ASIC, 2 MB): a 1280x1024 mode at 8 bits per pixel and a Bt485
RAMDAC with a 32x32 or 64x64 cursor. Its ECU file is `!CPQ3112.CFG`
("COMPAQ QVision 1280/E Graphics Controller for Alpha AXP"); set it up
as above. DEC OSF/1 V3.0 and V3.2G find it, but run X at 1024x768
only. V2.0 does not know its EISA ID.

`qvision-romfile=` gives the firmware the card's own 64 KB option ROM
to run instead of the VGA BIOS: the two EPROMs interleaved, even bytes
from one, odd bytes from the other. The card shows it at C0000 as two
32 KB banks. Tested with the 1280/E ROM: the SRM console, the ECU and
OSF/1 work with it. The ROM is not in LEMU.

## Graphics: ATI Mach32

`-M jensen,mach32=on` puts an ATI Mach32 ISA card in the machine: a VGA
with 2 MB, the Mach32 engine and a 64x64 hardware cursor. DEC OSF/1
V3.2 finds it as "ATI32" and runs X at 1280x1024 with 256 colours. The
firmware runs the plain VGA BIOS (`vgabios.bin`).

The EISA configuration lists it as an ISA card:

1. Type `runecu`, then Y and Enter.
2. In step 2, add `!PHI8041.CFG` "Standard VGA controller" in slot 1.
   A QVision entry goes away when the QVision is off.
3. Save, then quit QEMU and start it again.

The V3.2B X server runs 1280x1024 by itself. The V3.2C and V3.2G ones
start in 1024x768: add `-screen 1280` to its line in
`/usr/dt/config/Xservers` (CDE) or `/usr/var/X11/xdm/Xservers` (xdm).

The kernel needs the same lines as for the QVision (below). Some pixels
of thin dashed lines, and of lines cut at a window edge, are one off
from the X server's drawing in pixmaps. The DEC driver sends these
lines so.

## DEC OSF/1

DEC OSF/1 V2.0 and V3.0 install from their CDs and boot from the SRM
console (`b dka0`). It needs:

- On the CD: the same RRD42 options as OpenVMS (above), but without
  `quirk_mode_page_rw_error_vms`.
- A disk of 2 GB or more for the default layout (on 1 GB /usr does
  not fit).
- `qvision=on` and the QVision in the EISA configuration, for X
  (V3.2: `mach32=on` for 1280x1024). The
  kernel needs `controller vga0 at * slot ? vector vgaintr`,
  `pseudo-device ws` and `pseudo-device xcons` in its configuration.
- The serial ports are 16450s: the machine turns off the FIFO of the
  serial device, else OSF/1's serial console is garbled.
- Its network card is the DE422 (`ln0`).
- IEEE floating point with software completion (`cc -ieee_with_inexact`,
  and the C compiler itself when it folds constants) works since the
  21064 arithmetic traps were fixed (EXC_ADDR, the EXC_SUM register
  mask, results written before the trap, INV only for denormals).
  Before that cfe died with "Floating point exception".
- Its idle loop halts the CPU (`osf-idle`, on by default). V3.0 has a
  new idle loop that also zeroes free pages and keeps the context
  switch flag on the kernel stack, in mapped memory: matched since
  69ed329b8a. V3.2 also drains a work queue in the loop (3d1de92410),
  and V3.2G also calls gh_zero_memory() there (2210961790).
- The X server puts the keyboard in scancode set 3, then sends Set
  Default (F6). The PS/2 keyboard keeps set 3 on F5 and F6 since
  b16117cdc8; before it Ctrl, Alt, `\|`, the arrows and the F-keys were
  wrong in X.
- The floppy works since 9e54a8afa9 (`dma-latency-us`, 1 ms on the
  Jensen): the driver starts a READ from its motor timer and fails with
  "FDI: I've fallen and I can't get up, ERROR #112" when the transfer
  ends at once.
- The clock: the firmware keeps the RTC year small (the year minus
  1980), and rejects current years. V2.0 to V3.2B take the year from
  the root file system, so their kits run the RTC 28 years back. The
  V3.2C clock patch (in DUV32CAS00004) and V3.2G read the RTC year from
  1952: their kits run the RTC on today, and OSF/1 shows today minus 28
  years.

The kits are `osf20axp-lemu` (`osf20/`), `osf30axp-lemu` (`osf30/`),
`osf32baxp-lemu` (`osf32b/`), `osf32caxp-lemu` (`osf32c/`) and
`osf32gaxp-lemu` (`osf32g/`), with patches and GNU tools.
