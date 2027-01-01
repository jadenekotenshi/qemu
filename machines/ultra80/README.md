# Ultra 80 (sun4u with PCI)

**TL;DR** `-M ultra80` is a Sun Ultra 80, or an Enterprise 420R: one to four
UltraSPARC-II at 450 MHz, PCI, and Sun's own OpenBoot 3.31. Each CPU runs in a
thread of its own.

```
qemu-system-sparc64 -M ultra80 -smp 4 -m 1024 \
    -drive file=disk.qcow2,if=scsi,bus=0,unit=0 \
    -drive file=cd.iso,if=scsi,bus=0,unit=6,media=cdrom,readonly=on,format=raw \
    -nic user
```

## Options

- `-smp 1` to `-smp 4`.
- `-m`: up to 4096.
- An idle CPU spins on the real machine. LEMU halts it in the idle loop of
  Solaris; `-M ultra80,idle-halt=off` turns that off. Other guests keep a host
  core busy per CPU when there is more than one.
- Screen: the Creator (`-vga std`, the default), two of them
  (`-M ultra80,creators=2`), or a PGX64 (`-vga ati`). With a screen the console is
  there, with a Sun type 5 keyboard and mouse.
- PGX64s next to the Creators or each other:
  `-device ati-rage-pro,vram-mb=8,addr=2`, `addr=4` and `addr=5`. After a change of
  cards boot Solaris once with `boot -r`. X takes several screens:
  `Xsun :0 -dev /dev/fbs/ffb0 -dev /dev/fbs/ffb1 -dev /dev/fbs/m640`. Each screen is a
  view of the LEMU window (Ctrl-Alt-1, Ctrl-Alt-2 and so on, or its View menu).
- More network cards: `-netdev user,id=n2,net=10.0.9.0/24 -device sunhme,addr=4,netdev=n2`.
  Solaris gives every `hme` the machine's address unless `local-mac-address?` is `true`.
- `-nographic`, or `-vga none`: no screen and no keyboard, so the console is on
  ttya.
- PCI slots: devices 2, 4 and 5 on the 33 MHz bus (`bus=pciB`), and device 1 on the
  66 MHz bus (`bus=pciA`). A PGX64 made by `-vga ati` is device 2.
- SCSI: two channels of a 53C876. `bus=0` has the disks inside, `bus=1` is the
  connector at the back. `boot disk` is target 0 and `boot cdrom` target 6.
- `-prom-env name=value` sets an OpenBoot variable for this start. To keep
  `setenv` and `nvalias`, give the NVRAM 8 KB of zeros
  (`truncate -s 8192 nvram.bin`):
  `-drive file=nvram.bin,if=none,id=nv,format=raw -global sysbus-m48t59.drive=nv`.

## Installing Solaris

See `machines/ultra2/README.md`; it is the same here, also the fonts that an install
by hand of Solaris 10 leaves out. A disk installed on an Ultra 2 does not start as it
is: its `/dev` has the names of that machine's devices.

## The BSDs and Linux

NetBSD, OpenBSD and Debian run with four CPUs, FreeBSD 12.4 best with one (see below). A
disk installed on an Ultra 2 starts here after small changes:

- NetBSD 11.1: nothing for the disk, but the network card may need its name changed
  in `/etc/rc.conf`, and `/etc/fstab` must not list disks that are not there. For X on
  the Creator use the `sunffb` driver.
- OpenBSD 8.0 and FreeBSD 12.4: nothing.
- Debian (sparc64 port): before the move add `sym53c8xx` and `sunhme` to
  `/etc/initramfs-tools/modules` and run `update-initramfs -u`, or it does not find
  its disk. The network card is `enp0s1f1` in `/etc/network/interfaces`.

X on OpenBSD: unpack the four X sets from the install CD and restart. For the Creator name
the `wsfb` driver in `/etc/X11/xorg.conf`, as on the Ultra 2. For the PGX64 name `mach64`
and put `machdep.allowaperture=1` in `/etc/sysctl.conf`, or X stops with `Unable to map mmio
aperture`. FreeBSD has no X for sparc64 any more.

FreeBSD panics with `trap: memory address not aligned` soon after the start of the other
CPUs: in 17 of 27 starts with `-smp 4` on a busy host, in 1 of 15 with `-smp 2`. This is
a race in FreeBSD, not in LEMU. `cpu_switch` in `sys/sparc64/sparc64/swtch.S` loads the
new thread's `PCB_SP` and `PCB_PC` first, and only then waits until the other CPU has
let go of the thread, so it can get the old values. On a real machine the other CPU is
done long before; here the host may stop it in between. With the two loads repeated after
the wait, in a patched copy of the kernel, none of 18 starts with four CPUs panicked, and
the 4 that were left to go on reached the login. Use `-smp 1` for the kernel as released.

X on Debian: the packages, the Creator's driver and the Xfce setting are in
`machines/ultra2/README.md`. The packages may bring a newer kernel for one CPU, which
GRUB then starts: set `GRUB_DEFAULT` to the `-smp` one. For the PGX64 install
`xserver-xorg-video-mach64` and name it in `/etc/X11/xorg.conf.d/pgx64.conf`:

```
Section "Monitor"
    Identifier "monitor"
    HorizSync 30-94
    VertRefresh 48-120
EndSection
Section "Device"
    Identifier "pgx64"
    Driver "mach64"
    Option "RenderAccel" "off"
EndSection
Section "Screen"
    Identifier "screen"
    Device "pgx64"
    Monitor "monitor"
    DefaultDepth 24
    SubSection "Display"
        Depth 24
        Modes "1280x1024"
    EndSubSection
EndSection
```

Without `RenderAccel off` the driver blends with the card's 3D engine, which is not
emulated: thin letters and window edges are missing.

## What the guests needed

| Symptom | Fix |
|---|---|
| With two CPUs or more LEMU stopped at an illegal instruction | OpenBoot parks the other CPUs with the SHUTDOWN instruction before it resets the machine |
| OpenBoot asked for the floppy's interrupt status forever | the drive is unit 2, and a seek has to report that (`four-units`) |
| `data overrun: got too much data from target`, then no disk | the SCSI chip waits during SYNCHRONIZE CACHE (`wait-complete`) |
| Solaris 9: `Auto configure failed` in `format` | the disk has the mode page with its geometry |
| NetBSD: `sd0(esiop0:0:0:0): command timeout`, and a minute lost each time | NetBSD acknowledges an interrupt after it starts the next command, and that one was done already: the SCSI chip waits with a second interrupt for the first one's acknowledge, 10 ms at most (`wait-intf`) |
| Linux took no more input on ttya after a while | Linux answers a timeout next to a received block with another read command: the serial chip then reports the block again |
| FreeBSD lost part of what was typed or pasted on ttya | it reads the length of a full block too, which was still that of the last partial one |
| X.Org on the PGX64: a black square as the pointer | its image is in the last 1 KB of the card's memory, where the registers were also shown after the driver had turned them off there |
| No driver for the second Creator | its FCode takes `upa-portid` from the card's address |

## Tested

On an Apple M-series Mac, with four CPUs:

- OpenBoot with one to four CPUs and up to 4 GB; the Creator, a PGX64 or ttya.
- Solaris 10 1/13: installed by hand from its DVD, boots from disk, restarts and powers
  off; network (`hme`, user mode); the Java Desktop in 24 bits on the Creator and on
  a PGX64; X on two Creators, and on two Creators and two PGX64s together; a second
  `hme` is found.
- Solaris 9 (Update 8 DVD): installed by hand (52 minutes on a busy host), boots from
  disk, network, powers off; CDE in 24 bits on the Creator. One, two and four jobs at
  once: 5.9, 6.1 and 6.9 s for the calculation, 6.4, 7.1 and 7.6 s for starting programs.
- Solaris 8 2/04: the smallest package set from its first CD, boots from disk on ttya;
  four CPUs, network. That set (`SUNWCreq`) has no driver for the SCSI: add `SUNWpd`,
  `SUNWpdx`, `SUNWhmd` and `SUNWhmdx` with `pkgadd -R /a` before the restart.
- One, two and four jobs at once on Solaris 10: a calculation in `awk` takes 7.7, 7.1 and 8.3 s,
  starting 200 programs per job 4.1, 4.7 and 6.4 s.
- Four `gzip` and `gunzip` jobs with checksums, also with a `migrate` to a file and
  back in the middle.
- NetBSD 11.1: console on ttya, the Creator and a PGX64; network, powers off; X in 24 bits
  on the Creator with keyboard and mouse. One, two and four jobs at once: 8.8, 8.5 and
  7.5 s for a calculation, 6.1, 7.7 and 9.4 s for starting programs. Four `tar` and
  `gzip` jobs of 450 MB with checksums.
- Debian sid, Linux 7.0: console on ttya, the Creator and a PGX64; network, powers off. One,
  two and four jobs at once: 3.1, 3.4 and 3.3 s, and 4.1, 3.8 and 2.9 s. Four `tar`
  and `gzip` jobs of 480 MB with checksums.
  X in 24 bits at 1280x1024 on the Creator and the PGX64: twm and Xfce, keyboard and
  mouse, a picture of 65,536 colors without a wrong pixel.
- OpenBSD 8.0 (`GENERIC.MP`): console on ttya, the Creator and a PGX64; network, powers
  off; X in 24 bits on both cards with keyboard and mouse. One and four jobs at once: 2.6
  and 3.4 s for a calculation. Four `gzip` and `gunzip` jobs of 60 MB with checksums.
- FreeBSD 12.4: console on ttya, the Creator and a PGX64, with the keyboard; network, powers
  off. With four CPUs and the patched kernel, one and four jobs at once: 7.6 and 17.5 s
  for a calculation on a busy host; four `gzip` and `gunzip` jobs with checksums.
- Typing by a program on ttya, 2840 characters at a time: nothing lost on
  Solaris 9 and 10, NetBSD, OpenBSD, FreeBSD and Debian.
- Idle: about 7% of a host core at the DVD's shell, 11% with the Java Desktop.

## Limits

- No sound, and no floppy or parallel transfers: the EBus' DMA has no data path.
- OpenBoot measures the CPU's speed between two timer interrupts. On a busy
  host these are late and it gets up to 576 MHz instead of about 452. Solaris
  times by that value.
- Small writes through pipes are slower than on a two-CPU Ultra 2: 20000 blocks of 512
  bytes through three programs took 3.0 s against 1.6 s (Solaris 9 DVD, busy host). The
  cause has not been looked into.
- The BSDs and Linux keep a host core busy per CPU, also when idle.
- NetBSD empties the data cache of every CPU very often, 512 stores each time. That
  costs more here than on the real machine: the four `gzip` jobs took 485 s, and 3 minutes
  on Debian.
- The PGX64 has no 3D engine.
- Two starts of FreeBSD with one CPU, typed at all the way, stood still: one took no more
  input, in the other a program lost its `%g7` and trapped for ever. Neither came back in
  15 more such starts, and the cause is not known.
- OpenBoot shows the sound chip that is not there. FreeBSD says `pcm0: timeout waiting for
  autocalibration` and goes on; on OpenBSD turn `sndiod` off (`rcctl disable sndiod`).
