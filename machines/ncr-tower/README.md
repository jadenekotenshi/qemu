# NCR Tower 1632 (tower1632)

**TL;DR** `-M tower1632` is NCR's Tower 1632, also sold as the Tower XP
(class 3400): a Multibus UNIX system of 1983 to 1986 with a 68010. NCR UNIX
3.01 (1986, System V) installs from its 27 floppies, runs multi-user on two
serial ports and shuts down cleanly.

NCR's PROM is not needed, and no dump of it is known. `hw/m68k/ncr_tower.c`
does what it did: it loads NCR's own loader (the ISL) from the disk and
answers the calls that the loader and the kernel make to the PROM.

## Quick start

    qemu-system-m68k -M tower1632 -m 4 \
        -drive file=ncrunix301.img,format=raw,if=ide -drive if=floppy \
        -display none -serial mon:stdio

`ncrunix301/run.sh`, the start script of the kit, does the same with a qcow2
disk, and `release/mkrelease.sh` packs the kit. The console is the terminal;
Ctrl-A C switches to the QEMU monitor. Log in as `root`, no password.

## Options

| Option | Default | Use |
|---|---|---|
| `-m` | 4 | 1 to 8 MB, in steps of 256 KB |
| `-hda`, `-hdb` (`if=ide`) | none | hard disks h501 and h502: raw or qcow2 |
| `-fda`, `-fdb` (`if=floppy`) | an empty drive | floppy drives f501 and f502: 80 tracks, 2 sides, 8 sectors (640 KB) |
| first `-serial` | the terminal | port B, the console: `/dev/console`, `/dev/ttyb` |
| second `-serial` | none | port A: `/dev/ttya` |
| `-boot order=` | `ca` | `a` floppy, `c` hard disk |
| `-boot menu=on` | off | the ISL asks for the path of the kernel: `/unix`, then the space bar |
| `-M tower1632,kernel-path=PATH` | `/unix` | the file to start from the hard disk |
| `-M tower1632,manual=on` | off | the AUTO/MANUAL switch is on MANUAL |

A floppy without a boot block is skipped. Volumes 9 to 27 of the
installation set have one but no system on it, so the hard disk comes first.

## Install NCR UNIX 3.01

1. ImageDisk files: `tools/imd2img.py unix_*.imd OUTDIR` makes raw images.
2. Make the disk. The formatter looks for the drive's size, and the size of
   the image says which drive it is. 71633920 bytes is the HI86:

       qemu-img create -f raw ncrunix301.img 71633920

3. Start with floppy 1 in the drive:

       qemu-system-m68k -M tower1632 -m 4 -display none -serial mon:stdio \
           -drive file=ncrunix301.img,format=raw,if=ide \
           -drive file=unix_01.img,format=raw,if=floppy,readonly=on

4. Phase 1: answer `y` to format the disk, and `end` to both lists of bad
   blocks. Then come floppies 2 to 7 (installation file system) and 8
   (checksum). Change a floppy in the monitor:

       change floppy0 unix_02.img raw read-only

5. Phase 2 starts by itself: item 1. It copies the root file system.
6. Phase 3 starts by itself: item 1. Base volumes 1 to 15 are floppies 9 to
   23; answer `n` to volume 16. Optional volumes 1 and 2, the release
   definition, are floppies 26 and 27. (24 and 25 are NCR's diagnostics,
   which UNIX does not need.)
7. Log in as `setterm` and give the terminal (`vt100`).

The drives that the formatter knows, all with 512-byte sectors:

| Drive | Cylinders x heads x sectors |
|---|---|
| MS26, NC26 | 612 x 4 x 18 |
| SG27 | 306 x 8 x 17 |
| AT47 | 645 x 7 x 17 |
| MC52 | 830 x 6 x 17 |
| SG51 | 977 x 5 x 17 |
| HI86 | 823 x 10 x 17 |
| FJ86 | 754 x 11 x 17 |
| MC85 | 1022 x 8 x 17 |
| WR87 | 925 x 9 x 17 |
| MX43 | 918 x 15 x 17 |

Only HI86 was tried.

## Use

- UNIX starts in single-user mode. Log in as `startup` for multi-user mode,
  which NCR calls run level 1. `sa` has the system administrator's menus.
- Floppies: `/dev/rfd70` is the first drive. `/etc/format -d /dev/rfd70`
  formats one, on a raw image of 655360 bytes. The second drive has no
  device files: `/etc/mknod /dev/rfd71 c 7 7` and `/dev/fd71 b 2 7`. The
  second hard disk is `/dev/dsk/1s1`, `b 2 5`.
- `/etc/shutdown` ends with "You may halt the system". Then quit QEMU.
- Without an operator: "Additional Error Logging Facilities" (`sa`, System
  Reconfiguration, Update Operating System Software, internal update
  directory) links a kernel that goes to multi-user mode by itself, unless
  `manual=on`, and that has a fault light: `qom-get /machine fault-light`.
- Power failure: `system_powerdown` in the monitor takes the power away and
  `system_reset` brings it back. The RAM has a battery, so UNIX says "Power
  Recovery # 1 in progress" and all programs go on. To quit QEMU between the
  two, keep the RAM in a file, and start QEMU again with the same options:

      -object memory-backend-file,id=ram,size=4M,mem-path=ram.img,share=on \
      -M tower1632,memory-backend=ram -m 4

  Delete `ram.img` for a cold start.
- The clock: UNIX takes the time from the disk when it starts, and reads the
  clock chip only after a power failure. Set it with `date MMDDhhmmYY`. The
  year is 19YY.
- The kernel can be linked in the guest, with NCR's `cc` and `ld`:
  `config` and `make` in `/kernel/tower/cf`.
- An idle guest uses about 1% of a host CPU.

## The hardware

| Address | Part | Model |
|---|---|---|
| | MMU: 32 contexts, 64 segments of 32 KB, 2 KB pages | `hw/m68k/ncr_tower.c` |
| `e00100` | NEC uPD7201, 2 serial ports | `hw/char/upd7201.c` |
| `e00140` | Am9513: 60 Hz clock, time slice, baud rates | `hw/timer/am9513.c` |
| `e001c0` | MM58167 clock | `hw/rtc/mm58167.c` |
| `1f0200` (Multibus I/O) | fix/flex disk controller with an 8259A | `hw/block/tower_wd.c` |

There is no manual of the processor board or the disk controller here. All
of it comes from the kernel, its headers, the loader and the formatter on
the floppies. The CPU got the 68010's format $8 bus error frame, which
demand paging needs: `target/m68k/op_helper.c`. RTE starts the instruction
again; a real 68010 goes on in the middle of it.

Found out the hard way:

- The PROM must leave the outputs of the Am9513 high. The kernel does not
  set up the timers it does not use, and a low output is an interrupt.
- A disk command must be over as soon as it starts. The driver has one
  waiting budget for all the commands of its start-up, and a few 100 us
  each use it up: the kernel then crashes.
- An empty floppy drive must say it is ready, or UNIX has no floppy drive
  until the next start.
- The uPD7201's interrupt pending bit must not show a request that came
  after the read of the vector: the driver's interrupt routine would then
  loop for ever.
- After a power failure the kernel makes an ECC error on purpose: its
  interrupt, level 1, comes when the CPU is back at level 0, and there the
  kernel does its recovery.
- The in-service diagnostics (login `ncrm`) check the ECC of the hard disk:
  they write a sector with a wrong ECC, and the controller must correct it.
- Port A has a carrier only with both DCD and the SYNC input.

## Not emulated

- The PROM's start-up menu and its tests; diskettes 24 and 25 are not tried.
- ECC errors of the RAM, except the one that the kernel makes itself after a
  power failure. The cache.
- The other Multibus boards: tape, SCSI, the 8-port serial board, Ethernet.
  So there is no network; files go in and out on floppies or a serial port.
- Bad blocks: the list is stored, but no block is replaced.
- Guessed: the PROM release number (2.9) and the board number in it.
