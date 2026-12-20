# MIPS RC2030 and RS2030

The RC2030 is a MIPS Computer Systems server from 1989, also called the
M/12 or "Jupiter". The RS2030 workstation is the same board with a
1280x1024 graphics board, keyboard and mouse. Both run RISC/os, the UNIX
of MIPS Computer Systems.

**Work in progress.** RISC/os 4.52 boots from a SCSI disk to the login
prompt. On the RC2030 the console is the serial port. On the RS2030
(`-M rs2030`) it is the screen and keyboard, and RISCwindows (MIPS's X11R4
with Motif) runs with the mouse. Ethernet works on both.

The power-on tests pass. With the PROM variable `bootmode` set to `c`
(type `setenv bootmode c` at `>>`, it stays in the NVRAM), the PROM then
boots by itself: it loads sash, and sash boots `dksd(0,0,0)/unix`. A
failed test sets `bootmode` to `e`, and the PROM stops at `>>`.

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
2. Make a raw disk image `hd.img`, for example from a MAME disk:

       chdman extracthd -i hd.chd -o hd.img

3. Copy `run.sh` (RC2030) or `run-rs2030.sh` (RS2030) next to them and
   start it:

       QEMU=/path/to/lemu/build/qemu-system-mips64 ./run.sh

4. At the PROM prompt `>>` type `boot`. At the `sash:` prompt type
   `boot -f dksd(0,0,0)unix`.

The self-test takes about 33 seconds, as on the real machine. `run.sh`
gives `-icount shift=6`: the R2000 runs about as fast as the real one,
next to the V50. The PROM waits for the IOP in counted loops, and fails
when the R2000 runs much faster. The console shows:

    Initializing IOP Registers
    MMU Integrity Test...Passed
    ...
    Kick Start the R2000

## The RS2030 workstation

`-M rs2030` adds the graphics board: a 1280x1024 frame buffer with 8 bits
a pixel and a Bt458 RAMDAC, an AT keyboard on the 8042 and a Mouse
Systems mouse on tty0, as on the real machine. The PROM and RISC/os draw
their console in a framed window on the screen, unless the PROM variable
`console` is `0` or `1`. The first `-serial` is then tty1: put a getty on
it in `/etc/inittab` (`t1:234:respawn:/etc/getty tty1 co_9600 none LDISC0`)
to log in there too.

The X server of RISCwindows opens `/dev/mouse`, which must be tty0
(`ln /dev/tty0 /dev/mouse`).

### Installing RISCwindows

RISCwindows 4.00 comes on a QIC tape, and its `inst` reads only tapes.
LEMU has no SCSI tape yet. `mkrwdisk.py` puts the tape files on a disk,
each in a partition of its own (`mktardisk.py`), with a script that does
what `inst` does:

    python3 mkrwdisk.py RISCwindows_4.00_Jan91/ rw.img

Add `-drive file=rw.img,format=raw,if=scsi,index=1,readonly=on` and, as
root (the first read of a new disk fails once):

    dd if=/dev/rdsk/sdc0d1s0 count=1 >/dev/null 2>&1
    cd /tmp && tar xf /dev/rdsk/sdc0d1s0 && sh rwinstall.sh

It needs about 100 MB in `/usr` and takes some minutes. xdm starts at the
next boot; log in as root.

### Installing X11R5

`mkx11r5disk.py` puts a built X11R5 tree (`RISCos_X11R5.tar.zip`) on a
disk; its help says how to install it into `/usr/X11R5` after RISCwindows.
The X11R5 server and clients then run with RISCwindows' xdm setup and
mwm. A small script that points the links in `/usr/X11` at one or the
other lets you choose:

    cd /usr/X11
    for d in bin lib include man; do rm -f $d; ln -s ../X11R5/$d $d; done

## Options

| Option | Meaning |
|---|---|
| `-M rc2030,nvram=FILE` | The 64 bytes of DS1287 clock and NVRAM. LEMU writes changes back to the file |
| `-M rs2030,nvram=FILE` | The RS2030 workstation: graphics, keyboard and mouse |
| `-bios FILE` | The 256 KiB EPROM image from `mkrom.py` |
| `-m 4`, `8`, `12` or `16` | R2000 RAM in MiB (default 16) |
| `-cpu R2000` or `R3000` | The CPU (default R2000A with R2010A FPU) |
| `-global mips64-cpu.r3000-dcache=off` | No data cache model: the PROM cache tests fail |
| `-global mips64-cpu.r3000-dcache-user=on` | Keep the data cache model when user programs run. By default it stops at the first user program, since only the power-on tests need it, and starts again at the next reset. With it on, RISC/os runs several times slower |
| first `-serial` | RC2030: SCC channel A (tty0), the console of the PROM and RISC/os. RS2030: SCC channel B (tty1) |
| second `-serial` | RC2030: SCC channel B (tty1), a terminal port |
| `-nic ...` | The Am7990 Ethernet (model `lance`); RISC/os calls it `la0` |

MCP clients see the first port as `serial0`.

Snapshots and migration are refused for now: the IOP state is not saved yet.

## Network

The Am7990 is QEMU's PCnet core in LANCE mode. It reads and writes R2000
RAM directly, as on the board. The IOP reads the Ethernet address from
`-nic ...,mac=`. RISC/os sets up `la0` from `/etc/local_hostname`
(the host name, then the ifconfig arguments) and the host name's address
in `/etc/hosts`; add a default route in `/etc/init.d/netdaemons`
(`route add default GATEWAY 1`). It finds host names only in
`/etc/hosts`.

With user networking, keep the guest's address and tell QEMU to use its
network, for example:

    -nic user,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:2323-192.168.1.250:23

TCP runs at about 100 KB/s each way.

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
| `hw/mips/nec_v50.c` | V50 on-chip parts: interrupt controller, timers, serial unit, DMA |
| `hw/mips/aic6250.c` | AIC-6250 SCSI chip on a QEMU SCSI bus (`-drive if=scsi`) |
| `hw/mips/rs2030_video.c` | RS2030 graphics board: frame buffer, Bt458, vertical retrace interrupt |
| `hw/net/pcnet.c` | The Am7990 (shared with other machines); the glue is in `rx2030_iop.c` |

The V30 and V50 files are plain C with no QEMU calls and are under the
BSD-3-Clause license, so other emulators can use them too. The board
layout comes from MAME's `src/mame/mips/mips.cpp` (BSD-3-Clause).

## Notes

- The clock chip has no year. RISC/os takes the year from the time in the
  root file system and the rest from the clock. The disk of the MAME
  `rs2030` has a wrong time in it (MAME keeps the clock in BCD, but the
  IOP reads it in binary), so set the date once as root.
- QEMU's SCSI disk lacks mode pages 2 and 3; the kernel prints three SCSI
  errors at boot and goes on.
- The board's 8042 does not translate scan codes: the IOP sets the
  translate bit, but puts the keyboard in scan code set 1.
- A real keyboard ends its self-test (0xaa) about 300 ms after a reset.
  RISC/os never waits for it, and can hang when it comes in the middle of
  its commands (its LED commands are about 300 ms apart), so LEMU drops
  it. MAME does the same: it answers the reset as "set defaults".
- The R2000 and the V50 take turns in LEMU, 1 ms each. The firmware
  updates the IOPB (RISC/os's IOP blocks at 0x1000) in steps, and RISC/os
  can hang when it sees a step half done: its keyboard driver then sends a
  command while the last one still waits, and spins with interrupts off.
  So the V50's turn goes on until it has not written to the IOPB for
  0.5 ms (1 ms more at most).
- The RISC/os kernel also has a driver for a mouse on the V50's own
  serial port (major 42, `mouse_dc`), but RISCwindows does not use it.
- Memory has a parity bit per byte. The R2000 parity test stores words
  with Status.PZ set (parity bits written as zero) and expects a bus error
  when it reads them back. LEMU keeps only such bad bytes, and sends the
  uncached accesses to their pages through a checking region
  (`target/mips/system/r3000.c`).
- When RISC/os reboots, the IOP firmware holds the R2000 in reset (V50
  command 6 on port 0x2c0), copies the PROM into R2000 RAM again and lets
  the R2000 go (command 4). Command 7 is not known; LEMU ignores it.
- The Z8038 FIO is modelled on the V50's side only (port 1): its
  registers and FIFO, enough for the power-on test. Nothing drains the
  FIFO, and it raises no interrupts.

## Next steps

1. A SCSI tape, for `inst`.
2. FPU exceptions as R2000 interrupt 3.
3. The DS1287 alarm, the floppy, and a printer on port 2 of the Z8038.
4. Saving the IOP state, for snapshots.
