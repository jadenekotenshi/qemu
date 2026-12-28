# Sequent Symmetry (sequent-symmetry)

`-M sequent-symmetry` is Sequent's multiprocessor: 1 to 30 i486 processors, all
equal, on Sequent's own boards. It runs the `sb8000_unix` kernel of DYNIX/ptx
V4.1.3 (1996), as it is on the tape. The small EISA machine is `sequent-els`
([README.md](README.md)); its kernel `eisa_unix` can use one processor only.

    qemu-system-i386 -M sequent-symmetry -smp 4 -m 128 \
        -drive if=scsi,bus=0,unit=0,format=raw,file=symmetry.img \
        -nic user -display none -serial mon:stdio

    # online
     online: 0-3
    # offline 2 3
     online: 0-1
    offline: 2-3

The kit `dynixptx413x86-lemu.tar.lz` has an installed disk and 4 processors.
`ptx413/` holds its `run.sh`, `run.cmd`, `desktop.sh` and `README.txt`;
`../pc/release/pack.sh ptx413` packs it.

Four copies of a loop take 1.9 s on four processors, as long as one copy, and
3.9 s on two.

## Machine options

| Option | Default | Use |
|---|---|---|
| `-smp` | 1 | 1 to 30; a board ("SGS2") has 4 |
| `-m` | 64 | 8 MB to 2 GB |
| `-kernel FILE` | none | a kernel on the host, in place of `/unix` (or `/sb8000_unix`) on the disk |
| `vme=` | `on` | the VME bus. The network cards are on it |
| `root-slice=` | -1 | as for `sequent-els` |
| `boot-string=` | `wd(0,ROOT)unix -v` | what the kernel gets as its boot string |
| `idle-sleep=` | `on` | the kernel's idle loop polls memory and never halts. This changes the loop, in the copy in memory, so that an idle processor sleeps. `off` runs the kernel as Sequent built it, with one busy host CPU for each processor |

## Devices

| Device | In DYNIX/ptx |
|---|---|
| SLIC of each processor, and the bus between them (`hw/i386/sequent_slicbus.c`) | |
| SSM2 board, SLIC 60 (`hw/misc/sequent_ssm.c`) | `ssm0`: console, clock, boot strings |
| Disk on the SSM's SCSI bus | `wd0`: `/dev/dsk/wd0s2` |
| Tape there, SCSI ID 6 (`-device scsi-tape,scsi-id=6`) | `tm3`: `/dev/rmt/tm3` |
| VME bus of the SSM (`hw/misc/sequent_vme.c`) | `vme0` |
| Interphase 4207 Eagle (`hw/net/eagle.c`), short I/O 0x5000, level 5 | `eg0` (up to 4 `-nic`) |

Nothing here comes from a manual of Sequent's: none is known. The registers are
read from the kernel and from its headers in `/usr/include/sys`.

## A disk for it

The Base tapes hold both kernels. A disk that was installed on `sequent-els`
needs these changes (`ad0` becomes `wd0`, `we0` becomes `eg0`):

- device nodes `wd0*` in `/dev/dsk` and `/dev/rdsk`: major 25, minor = slice,
  255 for the whole disk; `/etc/vfstab` with `wd0`
- a kernel with TCP/IP and the LAN drivers. In `/usr/conf/uts/symmetry`, copy
  each `*.std` file to `*.smp`, then `/etc/config -m symmetry -c smp -a sb8000`
  and `make` in `../symmetry.smp`
- `eg0` in place of `we0` in `/etc/net_conf/iftab` and `/etc/net_conf/netd.inst`
- `wd(0,2)unix -v` as `n0` in `/etc/init.d/bootflags`

## What the kernel wants

- The CPU revision (slave register 0x0b of a processor) must be above 1. Else the
  kernel works around a bug of the first 486s and traps each FPU instruction.
- VME is used only if the revision of the I/O PIC is 0x12 or more ("obsolete
  PICw").
- An empty VME address must give an NMI, or each driver finds all its cards.
- The Eagle's scatter/gather lists count from the host buffer offset in the
  board's status block, which the driver takes to be 0x40000.
- `offline` says "has process bound to it" when a job is tied to that processor
  at that moment. Try again.
- `init 0` ends QEMU.
- `dmesg` reads the kernel's messages from the SSM's own memory.
- The clock is a count of seconds in the SSM: no trouble with the year, as on
  `sequent-els`.
- Backspace is Ctrl-H and DEL is the interrupt key. For a console in a window:
  `-chardev vc,id=c,cols=80,rows=25,ctrl-h=on -serial chardev:c`.
- Sequent's diagnostics (`ol_diag`): the processor tests pass. Of the Eagle's 13
  tests, 11 and 12 fail: this card makes no collisions and no bad CRCs.
