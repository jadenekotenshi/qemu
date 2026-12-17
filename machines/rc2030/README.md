# MIPS RC2030 and RS2030

The RC2030 is a MIPS Computer Systems server from 1989, also called the
M/12 or "Jupiter". The RS2030 workstation is the same board with a
1280x1024 graphics board, keyboard and mouse. Both run RISC/os, the UNIX
of MIPS Computer Systems.

**Work in progress.** Today:

1. The I/O processor runs its power-on tests and prints them on the console.
2. It copies the R2000 PROM from its EPROM into R2000 RAM and releases the
   R2000 from reset.
3. The R2000 runs the PROM: its cache, TLB, FPU and clock tests pass.
4. The PROM then tries the SCSI disks and waits for ever: the AIC-6250 is
   only a stub.

All IOP tests pass except the parallel port test: the Z8038 is only a stub.

## The board

The machine has two processors:

| Processor | What it does |
|---|---|
| R2000A + R2010A FPU, 16.67 MHz | Runs RISC/os. Sees only its RAM (up to 16 MiB), one command register and the graphics board |
| NEC V50, 10 MHz (an 80186-class CPU) | Runs the I/O processor (IOP) firmware from the EPROM. Drives every other chip |

The IOP drives the Z85C30 serial ports, 8042 keyboard controller, DS1287
clock and NVRAM, WD37C65 floppy, AIC-6250 SCSI, Am7990 Ethernet and
Z8038 parallel port. It also makes the clock tick for the R2000. The two
processors talk through mailboxes in R2000 RAM at 0x1000 and through
interrupts. LEMU runs the real V50 firmware in an interpreter.

## Running it

1. Make the EPROM image and a first NVRAM file from MAME's `rs2030.zip`:

       python3 mkrom.py /path/to/rs2030.zip

   This writes `rs2030.bin` (256 KiB, PROM 4.32) and `nvram.bin`.
   `-r 003` picks the older PROM 4.30.
2. Copy `run.sh` next to them and start it:

       QEMU=/path/to/lemu/build/qemu-system-mips64 ./run.sh

The self-test takes about 33 seconds, as on the real machine. `run.sh`
gives `-icount shift=6`: the R2000 runs about as fast as the real one,
next to the V50. The PROM waits for the IOP in counted loops, and fails
when the R2000 runs much faster. The console shows:

    Initializing IOP Registers
    MMU Integrity Test...Passed
    ...
    Kick Start the R2000

## Options

| Option | Meaning |
|---|---|
| `-M rc2030,nvram=FILE` | The 64 bytes of DS1287 clock and NVRAM. LEMU writes changes back to the file |
| `-bios FILE` | The 256 KiB EPROM image from `mkrom.py` |
| `-m 4`, `8`, `12` or `16` | R2000 RAM in MiB (default 16) |
| `-cpu R2000` or `R3000` | The CPU (default R2000A with R2010A FPU) |
| `-global mips64-cpu.r3000-dcache=off` | No data cache model: faster, but the PROM cache tests fail |
| first `-serial` | SCC channel B (tty1): the console |
| second `-serial` | SCC channel A (tty0): the mouse port on the RS2030 |

MCP clients see the console as `serial0`.

Snapshots and migration are refused for now: the IOP state is not saved yet.

## Debugging

- `-trace 'rx2030_iop_*'` shows the LED codes (the self-test steps), the
  commands between the two processors, keyboard and floppy commands.
- `-d guest_errors,unimp -D iop.log` logs unknown I/O ports and V50
  instructions the interpreter does not know.

## Code

| File | What it is |
|---|---|
| `hw/mips/rx2030.c` | The machine: RAM, PROM page, CPU, wiring |
| `target/mips/system/r3000.c` | R2000/R3000 caches: isolated cache, data cache, code stored in the instruction cache |
| `target/mips/tcg/system/tlb_helper.c` | R2000/R3000 MMU and exceptions (`r3k_*`, `r3000_do_interrupt`) |
| `hw/mips/rx2030_iop.c` | The I/O processor: V50 memory and ports, simple chip models |
| `hw/mips/nec_v30.c` | NEC V30 CPU core: 8086/80186 instructions and NEC extensions |
| `hw/mips/nec_v50.c` | V50 on-chip parts: interrupt controller, timers, serial unit, DMA registers |

The V30 and V50 files are plain C with no QEMU calls and are under the
BSD-3-Clause license, so other emulators can use them too. The board
layout comes from MAME's `src/mame/mips/mips.cpp` (BSD-3-Clause).

## Next steps

1. AIC-6250 SCSI with QEMU disks, so RISC/os can boot from a copy of the
   MAME disk.
2. Serial port interrupts and input, so the IOP firmware can serve the
   R2000's console.
3. FPU exceptions as R2000 interrupt 3.
4. Am7990 Ethernet, the DS1287 alarm and the floppy.
5. RS2030 graphics: Bt458 RAMDAC, frame buffer, keyboard and mouse.
6. Saving the IOP state, for snapshots.
