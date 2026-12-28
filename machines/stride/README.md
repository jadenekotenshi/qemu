# Stride 440 (stride)

**TL;DR** `-M stride` is the Stride 440 of 1984 from Sage Computer Technology,
later Stride Micro: a multi-user 68010 computer. UniStride 2.1, a UNIX System V
of 1987 with BSD networking, installs from its floppies and tape, runs
multi-user and stops cleanly. The p-System runs too.

It needs the boot ROM: `stride440.rom`, version 3.10 (`SG_3.10.rom`), 32 KB.

## Quick start

    qemu-system-m68k -M stride -m 4 -bios stride440.rom \
        -drive if=mtd,file=cmos.img,format=raw \
        -drive if=ide,file=unistride21.img,format=raw \
        -drive if=none,id=tape,file=unistride21.tap,format=raw,readonly=on \
        -display none -serial mon:stdio

Make `cmos.img` with 16384 zero bytes. The console is the terminal; Ctrl-A C
switches to the QEMU monitor.

- `telinit 2`: multi-user mode. Log in as `root`, no password.
- `sync; halt -q`: stop UNIX. You get the ROM's `>` prompt. Then Ctrl-A X.
- `IH` at the `>` prompt: start from the hard disk. `IF`: from the floppy.
- `BT H0,1`: start from the hard disk at power on. `BT`: do not.

A ready disk with the ROM and the p-System floppy is in the kit, see
`unistride21/README.txt`. The p-System changes its floppy code for each byte.
If it stops with an error on a slow computer, add `-icount shift=6`.

After an unclean stop, `telinit 2` repairs the root file system and starts
the machine again. Type `telinit 2` once more.

## Options

| Option | Default | Use |
|---|---|---|
| `-m` | 4 | 256 KB to 12 MB, in steps of 128 KB |
| `-drive if=ide` | none | hard disks 0 to 3: raw or qcow2, a list of tracks (see below) |
| `-drive if=floppy` | an empty drive | floppy drives 0 and 1: raw, 640 KB (80 x 2 x 8) |
| `-drive if=none,id=tape` | no cartridge | QIC-02 tape: a SIMH `.tap` image, 512-byte records |
| `-drive if=mtd` | not kept | the RAM with the battery: 16 KB, raw |
| `-serial` | the terminal | ports 0 (console) to 9 |
| `-nic` | NAT | the Omninet chip (`model=omninet`), see Network. `-nic none`: no chip |

A hard disk image has 10752 bytes for each track. The size gives the drive:

| Cylinders x heads | Image size |
|---|---|
| 615 x 4 | 26449920 |
| 512 x 8 | 44040192 |
| 830 x 5 | 44620800 |
| 830 x 7 | 62469120 |
| 1024 x 8 | 88080384 |
| 830 x 10 | 89241600 |
| 918 x 15 | 148055040 |
| 1224 x 15 | 197406720 |

## Install UniStride 2.1

1. Make an empty disk: `mkfile -n 89241600 unistride21.img` (Linux: `truncate -s`).
   Make the tape: `tools/mktap.py unistride21.tap tf1.cpio tf2.cpio tf3.cpio
   tf4.cpio`.
2. Start with the Preparation floppy, DK0112I, and type `IF`. With its editor,
   make `WINFO.UNIX` from `WINFO.68.8`: delete the example text below "bad
   track map".
3. `X`, `WFORMAT`, `#4:WINFO.UNIX`, `A` (drive 0), `A` (format), `Y`. 2 minutes.
4. Space, Enter, Enter. `F`, `T`. Now put in DK0114J. `#4:`, `#9:`, `Y`.
5. Put the first floppy back. `Q`, `H`, `Y`.
6. Put in DK0113J, type `IF`. Put in DK0115I (a copy, writable), press a key.
7. At the `#` prompt:

       mkfs /dev/wd0 15008 1 128
       mkfs /dev/wd2 99728 1 128
       mount /dev/wd0 /x; cd /x; cpio -iBdm < /dev/rmt8
       cd /; umount /dev/wd0; mount /dev/wd2 /x; cd /x
       cpio -iBdm < /dev/rmt8      (/usr)
       cpio -iBdm < /dev/rmt8      (the manual pages)
       cpio -iBdm < /dev/rmt8      (sources)
       cd /; umount /dev/wd2; sync; halt -q

8. `BT H0,1`, then `IH`. Set the date once with the year: `date 1226190587`.

## Network

The Stride has a chip for Corvus Omninet, a 1 Mbit/s network of up to 64 nodes.
UniStride sends plain IP packets through it. QEMU puts them on Ethernet, with
ARP, so the guest can talk to the computers of today.

With NAT, which is the default:

    ifconfig om0 down
    ifconfig om0 10.0.2.15 netmask 255.255.255.0
    /etc/route add default 10.0.2.2 1

- Put these lines in `/etc/rc.local`, in place of its `ifconfig om0` line.
  Names come from `/etc/hosts`: UniStride has no DNS.
- The last byte of the guest's address must be 1 to 63: it is the node number.
- The guest reaches only addresses of its own block of 64 directly. On a LAN
  use `netmask 255.255.255.192` and a gateway in that block for the others.
- To change the address, first type `ifconfig om0 down`. The driver gives a new
  node number to the chip only when it starts it.
- Into the guest: `-nic user,hostfwd=tcp:127.0.0.1:2323-:23`, then telnet to
  port 2323. `ftp` out of the guest does not work through NAT, as it uses the
  old active mode. Between two Strides, and from the host on a `vmnet` network,
  it does.
- Two Strides on one cable: `-nic socket,listen=127.0.0.1:2398` and
  `-nic socket,connect=127.0.0.1:2398,mac=52:54:00:12:34:57`.

Messages that are not IP, such as those of the p-System's network, go nowhere.
`-trace 'omninet*'` shows the commands and the packets.

## Not there

The 32081 FPU, the graphics board, the printer.
