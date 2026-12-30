# Motorola MVME1600

`hw/ppc/mvmeppc.c` holds the PowerPC MVME machine type `-M mvme1600`.

## MVME1600-001

`-M mvme1600` is a VMEmodule single board computer: an MVME1600-001 base
board with either a PowerPC 603 (MVME1603) or a 604 (MVME1604). The
memory map, the PCI and ISA devices, the board CSRs and the interrupt
routing follow Motorola's *MVME1603/MVME1604 Single Board Computer
Programmer's Reference Guide* (V1600-1A/PGX) and *Installation and Use*
manual (V1600-1A/IH3).

It boots whatever is in its 1 MB of flash, which the PM604 keeps in two
512 KB banks at `0xff000000` and `0xff080000` and repeats every 1 MB
over the top 16 MB. PPCBug is the firmware the board shipped with. Its
two ROM images are the two banks, so join them in order:

    cat ppcbug23-a.bin ppcbug23-b.bin > ppcbug.bin

Give it an NVRAM backing file and run it with a graphical display (or
`-vnc :0`), with `-icount` recommended for PPCBug's clock loop:

    qemu-system-ppc -M mvme1600 -m 32 -icount shift=6 \
        -bios ppcbug.bin \
        -drive file=nvram.bin,if=none,id=nvram,format=raw \
        -global isa-m48t59.drive=nvram \
        -vga cirrus

PPCBug's console on this board is the VGA screen and the 8042 AT
keyboard, not COM1: `Serial port 1` carries no firmware console
traffic. The video chip on the board is a Cirrus GD5434 at PCI device
15, which is the default `-vga` (`cirrus`); do not use `-vga std`.
`-drive if=pflash` takes a writable 1 MB flash image instead of a
read-only `-bios`.

## What PPCBug reports

- `NVRAM Header Test Failed`, `Configuration Data Failure` and
  `Board Reset Failure` appear only on a blank NVRAM. Boot once with the
  `nvram.bin` backing file above and then start PPCBug a second time with
  the same file: the configuration data is kept and PPCBug goes to its
  system menu without those errors. Press `<ESC>` at the `Press <ESC> to
  Bypass` prompts to skip SelfTest, AutoBoot and NetBoot and reach the
  menu (`Enter Menu #:`); menu item `3` goes to the `PPC1-Diag>` test
  prompt and `he` lists its test groups and commands.
- `MPU Clock Speed =4295Mhz` comes from the default clocking: PPCBug times
  a loop against the CPU time base, which barely moves on the host-based
  clock. Starting QEMU with `-icount` makes it print a real speed instead
  (about 148 MHz with `-icount shift=6`). `BUS Clock Speed` reads 66 MHz
  either way, matching the 66 MHz processor bus.
- The two `Does Not Match the Board Configuration` warnings come from
  PPCBug comparing the measured clocks with the board data in NVRAM,
  which is not filled in (`cnfg` shows `MPU Clock Speed = "????"` and
  `BUS Clock Speed = "????"` and blank board fields). They stay with a
  saved NVRAM and are warnings, not test failures.
- `Parity NOT Enabled (DRAM Controller Revision Error)` stays: QEMU's RAM
  has no parity, so PPCBug cannot enable it.

Self-tests that pass at `PPC1-Diag>` include `SCC ACCESS`, `SCC IRQ`,
`PC16550 REGA`, `PC16550 IRQ`, `PC16550 BAUD`, `PAR87303 REG`,
`Z8536 REG`, `Z8536 IRQ`, `Z8536 LNK`, `I82378 REG` and `I82378 IRQ`.
`Z8536 CNT` currently times out waiting for a counter terminal-count
interrupt. `SCC ILPBCK` and `SCC BAUDS` are manual/loopback tests outside
the boot SelfTest set and time out without external serial loopback.

## What is modelled

- MPC105 "Eagle" PCI bridge and memory controller, with the PReP address
  map A the reference guide describes.
- i82378 (IBC): the two 8259 pairs, the 8254 timer and the DMA
  controllers, and the ISA bus. Its 16-bit BIOS timer down counter at
  ISA I/O `0x78`-`0x7b` (1.04 MHz clock) is also modelled, which
  `PC16550 BAUD` uses for its timeouts. The `ack-eoi` property (set on
  this board) acknowledges and ends 8259 requests on the CPU's external
  interrupt acknowledge pulse, which PPCBug relies on instead of
  sending INTA and EOI itself.
- Board CSRs at ISA I/O `0x800`: CPU configuration, software readable
  header, board configuration and DRAM size.
- M48T18 RTC with 8 KB of NVRAM (`isa-m48t59`, ports `0x74`-`0x77`).
- PC87303 ISASIO with its configuration ports at `0x398`/`0x399`:
  COM1 at `0x3f8` on IRQ4, COM2 at `0x2f8` on IRQ3, the floppy
  controller at `0x3f0` on IRQ6/DMA2, LPT1 at `0x3bc` on IRQ7, and its
  8042 keyboard and mouse controller. Software can move or disable
  these through the configuration registers, as on the board. Nothing is
  plugged into the LPT connector, so its status pins read low (the
  `PAR87303 REG` test value `0x07`).
- Z85230 ESCC (serial ports 3 and 4) at `0x840`-`0x843`: channel B
  control and data, then channel A control and data, with an 8 MHz serial
  clock, baud rate generator zero-count interrupts (`brg-zero-count`)
  and plain WR2 readback on interrupt acknowledge (`iack-wr2`). It
  shares ISA IRQ9 with the CIO.
- Z8536 CIO at `0x844`-`0x847`: Port C, Port B and Port A data and the
  control register, with its pseudo interrupt acknowledge port at
  `0x84f` shared with the ESCC. The CIO answers when it has a pending
  interrupt; otherwise the pseudo IACK port returns the ESCC's vector.
- PCI: 53C810 SCSI at device 12 on IRQ14, VME2PCI at device 13 on
  IRQ11, PCnet Ethernet at device 14 on IRQ10, GD5434 video at device
  15 on IRQ15. The PMC slot is the free device 16.
- VME2PCI and the VMEchip2 register window: chip ID and revision, the
  location monitor and signal register, the board status register and
  the general purpose registers.
- The front panel: the six LEDs CHS, BFL, CPU, PCI, FUS and SYS in a
  window of their own. CHS and BFL are yellow, the others green. BFL
  follows the BRDFAIL output of the CIO (Port A bit 6), which software
  sets. FUS and SYS are lit while the board has power and is the VMEbus
  system controller. There is no checkstop, so CHS stays dark; the CPU
  light is on while the CPU runs and the PCI light follows PCI SCSI
  traffic (the DBB and IRDY bus signals themselves are not modelled).

## What is not modelled

- The VMEbus itself: no cycle reaches it, and the VMEchip2 DMA
  controller, its tick and watchdog timers and the arbiter do nothing.
- The board signals behind the Z8536 CIO port pins: the pins read the
  CIO's `port-in` value (`0xffffbfff` here, which supplies the `0x80`
  fuse status on Port B that PPCBug expects), but the fuse hardware,
  the SCSI terminator status and control, the ABORT switch on PB7 and
  the modem control lines are not wired to anything.
- The IDE interface of the PC87303: it is only a pair of chip selects
  and a buffer, and the board does not wire a disk to it.
- The ABORT and RESET switches, and the mezzanine module ID of the
  synchronous serial ports.
- The enable bit of the i82378 BIOS timer (PCI configuration offset
  `0x80`): the timer always answers at `0x78`.
