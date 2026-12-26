# Sequent EISA machine (sequent-els)

`-M sequent-els` is Sequent's one-processor EISA machine: an i486, PC AT parts,
an Adaptec AHA-154x and the SLIC, Sequent's interrupt and lock chip. It runs
DYNIX/ptx V4.1.3 (1996), the `eisa_unix` kernel. The Symmetry's own kernel
(`sb8000_unix`) needs Sequent's boards, which are not emulated.

The SLIC, the memory layout and the tape commands are ported from the MAME
driver of <https://github.com/ajfa/mame-dynix-ptx> (BSD-3-Clause).

## Quick start

    qemu-system-i386 -M sequent-els -m 64 \
        -drive if=scsi,index=0,format=raw,file=dynixptx.img \
        -nic user,model=wd8003 -monitor stdio

There is no firmware: no dump of it is known. The machine itself loads `/unix`
(or `/eisa_unix`) from the root file system at each reset, as Sequent's `/boot`
does. So a kernel that was linked in the guest starts with `init 6`.

## Machine options

| Option | Default | Use |
|---|---|---|
| `-m` | 64 | 8 MB to 1 GB |
| `-kernel FILE` | none | a kernel on the host, in place of `/unix` on the disk |
| `console=` | `vga` | `vga`, `com1` or `com2`: the kernel's console |
| `root-slice=` | -1 | the disk slice with the root file system. -1: the highest of 1 to 9 with a UFS, else 0 (the install root) |
| `boot-flag=` | 0 | the kernel's `RB_*` flags: 2 is single user |
| `boot-string=` | `ad(0,ROOT)unix -v` | what the kernel gets as its boot string |
| `idle-hlt=` | `on` | the kernel's idle loop never halts the CPU: put a `hlt` in the copy in memory. An idle guest then uses 2% of a host CPU, not 63% |

## Devices

| Device | Address | In DYNIX/ptx |
|---|---|---|
| SLIC (`hw/misc/sequent_slic.c`) | 0xf8000000, 0xc8000000 | |
| AHA-154x (`aha154x`) | 0x330, IRQ 11 | `hac0` |
| Disk, SCSI ID 0 | | `ad0` |
| Tape, SCSI ID 6 (`scsi-tape`) | | `tm0`: `/dev/rmt/tm0`, `tm0n` does not rewind |
| WD8013EBT (`wd8003,model=8013ebt`), from ptx/LAN V4.1.1 | 0x2a0, IRQ 10, memory 0x84000 | `we0` (a second `-nic`: 0x2c0, IRQ 15) |
| VGA text, PS/2 keyboard | | `kd0` |
| COM1 | 0x3f8 | `asy0`; `altcon` while the console is the VGA |

The kernel has no mouse driver, and there is no X server for this machine on
the tapes. ptx/WINDOWS is X clients and `xdm`: use an X server on another
computer, see below.

## Tapes

`scsi-tape` holds a tape in a SIMH `.tap` image: a record is its length (32 bits,
little endian), the data, a pad byte if the length is odd, and the length
again; a length of 0 is a filemark.

    -drive if=none,id=t0,format=raw,file=ptx413.tap,readonly=on \
    -device scsi-tape,scsi-id=6,drive=t0

- Another tape: `change t0 FILE.tap raw` in the monitor (`raw read-write` to write).
- A blank tape is an empty file. It grows as the guest writes.
- `vendor=`, `product=` and `ver=` change the INQUIRY data. The default is an
  Archive Viper 150, which DYNIX/ptx looks for.

## Install

Put the miniroot (file 13 of the first Base tape) in slice 0 of a disk that has
a VTOC, with the tape in the drive. The machine starts the miniroot, because no
other slice has a file system yet. Then `/loadtape`: root `ad0s2`, no VTOC, usr
`ad0s10`. It takes 80 seconds.

## Graphical desktop

`xdm` runs in the guest once ptx/WINDOWS is installed. With an X server on the
LAN and a bridged guest: `Xephyr :1 -screen 1152x900 -query GUEST`. Through QEMU's
NAT, forward the port and tell the server its own address:

    -nic user,model=wd8003,hostfwd=udp:127.0.0.1:10177-:177
    Xephyr :1 -screen 1152x900 -listen tcp -from HOST_IP -port 10177 -query 127.0.0.1

The root menu is on the middle mouse button.

## What the kernel wants

- `c_mmap` in `struct config_desc` has a bit for each 512 KB (`MC_CLICK`), and
  the second one must be 0: that is adapter memory. Else the kernel uses the
  VGA's memory as RAM, and panics when the console scrolls.
- The year has two digits, and 00 to 69 is a bad clock. The machine goes back
  28 or 56 years: 2026 is 1998, with the same weekdays.
- "Bad 'usrlimit' password": without Sequent's license code there is one login
  at a time. The xterms of an `xdm` session start only while nobody is logged in
  on the console.
- `root` can log in on the console only.
- "Halted." after `init 0`: quit QEMU, or press Enter twice to start again.
- `ftpd` fails in passive mode ("Can't open passive connection"). Use active mode.
