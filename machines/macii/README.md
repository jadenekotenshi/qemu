# A/UX 2.0 and 0.7 on the Macintosh IIx (macii)

**TL;DR** `-M macii` is LEMU's Macintosh IIx: a 68030 and 68882, Apple's
ROM 97221136, and NuBus with the Apple Macintosh Display Card 8•24 in
slot 9. It boots System 6 and A/UX 2.0 from a SCSI disk. A/UX 2.0 does
not start on the q800 ("This startup disk will not work on this
Macintosh model").

    qemu-system-m68k -M macii -m 32 -bios 97221136.rom \
        -drive file=pram.img,format=raw,if=mtd \
        -device scsi-hd,scsi-id=0,drive=hd0 \
        -drive file=root.img,format=raw,if=none,id=hd0

Kit: aux20macii-lemu.tar.lz (aux20/: run.sh, run.cmd, README.txt; pack with
release/mkrelease.sh). It has a 1152x870 screen, serial0 on telnet
port 32023, the Ethernet card on slirp (A/UX's telnetd on port 32123),
and Archaic (a browser for WRP) in /usr/local/bin. A/UX 0.7: aux07macii-lemu.tar.lz (aux07/), see below.

## Files

| File | Option | What it is |
|---|---|---|
| `97221136.rom` | `-bios` | Apple's ROM of the IIx, IIcx and SE/30, 256 KB. Not in this tree. |
| `341-0868.bin` | `-M macii,vrom=FILE` | The 8•24 card's Declaration ROM, 32 KB. Not in this tree. |
| `pram.img` | `-drive if=mtd` | The PRAM, 256 bytes. An empty file works: Mac OS fills it. |
| `root.img` | `scsi-hd,scsi-id=0` | The disk |

## Machine

- RAM: 1, 4, 5, 8, 16, 17, 20, 32, 64, 65, 68, 80 or 128 MB (two banks
  of SIMMs). The default is 8 MB.
- `monitor=N`: the monitor on the 8•24 card. Tested: 6, the 13" 640x480
  colour monitor (the default), 3, the Two-Page 1152x870 B&W monitor,
  and 0, the 21" 1152x870 colour monitor. The card's ROM picks a gamma
  table from it: on the 21" monitor, white is cream.
- VIA1, VIA2, the SCC (serial0 is the modem port, serial1 the printer
  port), the 5380 SCSI with pseudo-DMA, the ASC, ADB keyboard and mouse,
  NuBus slots 9 to E. The IWM is a stub: no floppy.
- Ethernet: `-nic ...,model=ae6` puts Apple's NuBus Ethernet card (a
  DP8390 with 16 KB of RAM, A/UX's `ae6` driver) in slot A, a second one
  in slot B. Its Declaration ROM holds the MAC address. Without such a
  `-nic` there is no card, so a guest set up without one keeps its slots.

## A/UX 2.0

- Power off: Special > Shut Down, or `/etc/powerdown` as root. VIA2 PB2
  turns the Mac off and QEMU ends. `/etc/shutdown` is the BSD one:
  `shutdown -h now`.
- Serial login: in `/etc/inittab`, change `00:2:off:/etc/getty tty0
  at_9600` to `respawn`, then `init q`. serial0 then has a login, for
  the lemu MCP's `serial-run`. Answer `TERM = (vt100)` with Return.
- Text console: in the login window, Options > Change Session Type
  (Cmd-S). Tab, Tab and the arrows pick Console Emulator; Return twice.
- Mouse: A/UX speeds up steps of 4 counts. The lemu MCP tools find that
  on the first move (about 15 s) and use steps of 2.
- Network: start with `-nic user,model=ae6,hostfwd=tcp:127.0.0.1:2323-:23`
  (or `vmnet-bridged`, with its own `mac=`). As root, build a kernel with
  the card's driver, set the address, and reboot:

  ```
  /etc/autoconfig -I -S /etc/startup -M /etc/master
  echo '0 10.0.2.15 10.0.2.255 255.255.255.0' > /etc/NETADDRS
  /etc/reboot
  ```

  - `-I` matters. The new kernel gets other device numbers, and `-I`
    makes `/dev/uinter0` and `/dev/snd` again for them. Without it the
    boot waits 90 s at "Launching...", then says "Error launching
    /mac/bin/Login" and gives a text login.
  - The boot's `autoconfig -a` does not add the card by itself.
  - `/etc/NETADDRS` is unit, address, broadcast, netmask. Without it the
    boot asks for the address on the console.
  - Slirp's gateway: `/usr/etc/route add default 10.0.2.2 1`. Commands
    are in `/usr/etc` (`ping`, `route`). The kit has this line in
    `/etc/rc`, and `nameserver 10.0.2.3` in `/etc/resolv.conf`.
  - The kernel has no NFS (no `nfs` in `/etc/master.d`): `mount -t nfs`
    says "unsupported file system type". To copy files in, serve them
    with `nc -l` on the host and run `telnet 10.0.2.2 PORT > file` in
    A/UX (uuencode binaries; `/usr/ucb/uudecode`).
  - Tested: ping, telnet in through the hostfwd port, and 530 KB each way.
- Screen size: if the Finder uses only part of a bigger monitor, the
  System file keeps the old size in its 'scrn' resource (the login window
  uses another System file, so it fills the screen). Remove it as root:

  ```
  cd "/mac/sys/System Folder"; cp System /tmp/Sys
  echo "delete 'scrn' (0);" > /tmp/d.r
  /mac/bin/rez -a /tmp/d.r -o /tmp/Sys
  ```

  Then Special > Logout, and `cp /tmp/Sys System`. Mac OS then uses the
  size of the monitor, whichever it is.

## A/UX 0.7

A/UX 0.7 is Apple's beta of 1987 ("UNIX/5.2: unixrl"), written for a
68020 with the 68851 PMMU and the first Macintosh II Video Card. It
starts without the Mac ROM: `-kernel` loads its COFF kernel as its
booter did.

    qemu-system-m68k -M macii,video=toby -m 8 -kernel unix \
        -drive file=pram.img,format=raw,if=mtd \
        -device scsi-hd,scsi-id=0,drive=hd0 \
        -drive file=aux07.img,format=raw,if=none,id=hd0

- `video=toby`: the Macintosh II Video Card (hw/display/nubus-toby.c,
  640x480, 1 bit). A/UX 0.7 knows no other card: without it the console
  does not open.
- `unix`: the kernel of the disk (`/unix`). The disk is the one made for
  Shoebill in 2014 (aux_beta_compacted.img).
- RAM: the kernel finds 8 MB, whatever `-m` says.
- `pram.img`: 256 bytes, byte 0 = 0xA8. `/etc/mactime` sets the date from
  the clock only when it finds 0xA8 there; else it says "non-volatile
  ram invalid".
- The disk's `/etc/inittab` had `co:respawn::` for the console getty,
  so there was no login. With `co::respawn:` and `is:2:initdefault:`
  it starts to `login:` (root, no password). It asks two questions:
  Return for the root file system, then `n` for the file systems.
- `/etc/reboot` runs RESET and jumps to the ROM. With `-kernel` the
  RESET resets the machine, which loads the kernel again.
- `/etc/shutdown` asks for a delay and a message, then ends in single
  user mode at "ENTER RUN LEVEL". Close QEMU then. Run it from csh: an
  interactive sh lives through its kill, and then the kernel panics in
  `disp_close` (a bad `q_ptr` as init opens the console), its sync
  returns to a broken stack, and the CPU halts on a double bus fault
  ("DOUBLE MMU FAULT").
- There is no floppy. `ps` needs `/dev/swap`
  (`/etc/mknod /dev/swap b 4 1`).

## The 5380 (hw/m68k/macii-scsi.c)

- DMA send: DRQ is on while the output latch is empty, as on the chip,
  so drivers write one more byte at the end.
- DRQ and IRQ go to VIA2 CA2 and CB2, active high. VIA2 latches its
  flags, as a real 6522 does (`live-drq=false`).
- A status read while the target waits for QEMU's disk I/O waits for
  that I/O. sash gives up after 125000 polls ("Protocol Error
  Processing SCSI request"), which a fast host CPU passes before the
  disk answers.
