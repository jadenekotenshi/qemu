# Ultra 2 (sun4u with SBus)

**TL;DR** `-M ultra2` is a Sun Ultra 2: one or two UltraSPARC-II, SBus, no
PCI, and Sun's own OpenBoot 3.25. Solaris 2.6 to 10 install from their CDs or DVDs
and boot from disk, on a cg6, a Creator3D (`-M ultra2,creator=on`) or ttya
(`-nographic`), with network and sound.

```
qemu-system-sparc64 -M ultra2,creator=on -m 1024 \
    -drive file=sol8.qcow2,if=scsi,bus=0,unit=0 \
    -drive file=cd.iso,if=scsi,bus=0,unit=6,media=cdrom,readonly=on,format=raw \
    -nic user
```

`sol26/run.sh`, `sol7/run.sh`, `sol8/run.sh`, `sol9/run.sh` and `sol10/run.sh` start
an installed disk.

## Options

- `-m 512`, 1024, 1536 or 2048: OpenBoot counts memory in groups of 512 MB.
- `-smp 2`: the second CPU. Solaris keeps an idle CPU spinning, as on the
  real machine: with two, an idle guest takes about 1.7 host cores.
- With one CPU LEMU halts it in the idle loop, as on sun4u: under 3% of a
  host core. `-M ultra2,idle-halt=off` turns that off. It is not done with two
  CPUs: a halted one could miss the work the other gives it.
- Screen: `-vga cg6` (the default, 1152x900, 8 bits; `-g` takes the other
  sizes of the card) or `-M ultra2,creator=on` (1280x1024, 24 bits). With a
  screen the console is there, with a Sun type 5 keyboard and mouse.
- More screens: `-device sun-cg6,slot=0` puts a cg6 into slot 0 to 3, next to the
  Creator or another cg6; `width=1024`, `1280` or `1600` changes its size from
  1152x900. In Solaris run `devfsadm` once (2.6: `drvconfig; devlinks`) for its
  device file, then start X with each screen:
  `X -dev /dev/fbs/ffb0 -dev /dev/fbs/cgsix0`. Each screen is a view of the QEMU
  window (Ctrl-Alt-1, Ctrl-Alt-2 and so on, or its View menu).
- `-nographic`, or `-vga none`: no screen and no keyboard, so OpenBoot and
  Solaris use ttya. To have the console on ttya with a screen:
  `-prom-env input-device=ttya -prom-env output-device=ttya`.
- More Ethernet cards: `-device sun-hme-sbus,netdev=n1,slot=0 -netdev user,id=n1`
  puts an SBus `hme` card into slot 0 to 3. The cg6 is in slot 2; with the
  Creator or no screen that slot is free. Each `-nic` after the first, which is
  the Ethernet on the board, also gets a card, in the first free slot. As on
  a real one all ports use the machine's own MAC address unless OpenBoot's
  `local-mac-address?` is true (`-prom-env 'local-mac-address?=true'`): set that
  for two ports on the same network. OpenBSD always uses the card's own.
- Other SBus cards, network and SCSI: see "SBus cards" below.
- `-audiodev coreaudio,id=snd -machine audiodev=snd`: the CS4231.
- `-prom-env name=value` sets an OpenBoot variable for this start.
- NVRAM: without a file each start gets OpenBoot's defaults. To keep
  `setenv` and `nvalias`, give it 8 KB of zeros (`truncate -s 8192 nvram.bin`):
  `-drive file=nvram.bin,if=none,id=nv,format=raw -global sysbus-m48t59.drive=nv`.
- Floppy: `-drive file=disk.img,if=floppy,format=raw`, a 1.44 MB image (1474560
  bytes). `change floppy0 other.img raw` in the monitor puts in another one. In
  Solaris it is `/dev/rdiskette`; stop the volume manager first
  (`/etc/init.d/volmgt stop`) or use it through `volcheck`. A 2.6 installed
  without the drive's device files gets them with `drvconfig -i fd; devlinks`.
  A guest that ejects the disk (`eject floppy`, `eject fd0`, OpenBoot's
  `eject floppy`) empties the drive: QEMU closes the image, and `change floppy0`
  puts in the next.
- `boot cdrom` in OpenBoot is SCSI target 6, `boot disk` target 0.

## SBus cards

Slots 0 to 3 take these. Without `slot=` a card goes into the first free one; the
cg6 of `-vga cg6` is in slot 2. In Solaris run `devfsadm` once after adding a card
(2.6 and 7: `drvconfig; devlinks; disks`), or boot with `-r`.

| Card | Option | Solaris driver |
|---|---|---|
| SunFastEthernet, one `hme` | `sun-hme-sbus,netdev=n1` | `hme` |
| Quad FastEthernet, four `hme` | `sun-qfe-sbus,netdev0=n1,netdev1=n2,netdev2=n3,netdev3=n4` | `qfe` |
| Gigabit Ethernet, fiber (501-4375) | `sun-gem-sbus,netdev=n1` | `ge`, from 8 on |
| Lance Ethernet with its own buffer | `sun-le-sbus,netdev=n1` | `le`, not in 10 |
| QuadEthernet, four 10 Mbit/s ports | `sun-qe-sbus,netdev0=n1` to `netdev3=` | `qe`, up to 8 |
| Fast/wide SCSI, QLogic ISP1000 | `sun-isp-sbus,id=fw` | `isp` |
| SunSwift: fast/wide SCSI and `hme` | `sun-swift-sbus,id=swift,netdev=n1` | `fas` and `hme` |
| SunPC, a PC's 133 MHz 5x86 (501-4230) | `sun-sunpc-sbus` | Sun's SunPC 4.2, up to 2.6: see "SunPC" |
| USB 1.1, four ports: see "USB" below | `sun-ohci-sbus,id=usb` | `ohci`, 8 and 9 |

A disk goes on a SCSI card's bus, which is named after its `id`:

```sh
-device sun-isp-sbus,id=fw -drive file=data.qcow2,if=none,id=d2,format=qcow2 \
    -device scsi-hd,bus=fw.0,scsi-id=2,drive=d2
```

- 501-4375 is the GEM card, which Solaris calls `ge`. The later GigaSwift is another
  chip (Cassini, `ce`) and is not here.
- The QuadEthernet has four MACE chips behind a QEC, not Lances.
- `differential=on` makes the ISP1000 the differential card.
- The cards' PROMs are written in C from what the drivers and OpenBoot need, not
  Sun's. They describe the card; OpenBoot cannot boot from it.
- OpenBSD 8.0 with the ISP1000 stops late in its boot: its interrupt handler returns
  without acknowledging the interrupt.
- FreeBSD 12.4 panics, in code outside the `isp` driver, with the ISP1000 in a slot
  after a `gem` or `qfe` card, or with two of them. Give the ISP1000 the lowest slot.
- Debian's driver for the ISP1000 needs a firmware file, `qlogic/isp1000.bin`, that it
  does not install.
- FreeBSD 12.4 has no `qe` driver, and Linux none for the SBus version of the `gem`.

## SunPC

`-device sun-sunpc-sbus` is the card for Sun's SunPC 4.2, which runs DOS in a
window. The card has the PC's processor. The PC's memory is in the Sun, and Sun's
program does the disks, the display and the rest. It is tested with Solaris 2.6;
the package's driver for the Ultra 2 is for 2.5, 2.5.1 and 2.6 only.

You need SunPC 4.2 (package `SUNWsunpc`) and should have its patch 105557-01. As
root, outside of the desktop (Command Line Login):

```sh
pkgadd -d /path/of/the/package SUNWsunpc
cd /path/of/105557-01 && ./installpatch .
/opt/SUNWsunpc/bin/sunpc_install
```

Then in the desktop, as a user other than root:

```sh
DFBOVERRIDE=1; export DFBOVERRIDE
/opt/SUNWsunpc/bin/sunpc
```

- `DFBOVERRIDE` makes SunPC draw through the X server. Without it text is right on
  the Creator, but graphics modes stay black or incomplete: for those SunPC expects
  the card to write to the frame buffer by itself, which is not modelled.
- Leave the terminal open: SunPC goes to the background and stops with it.
- The window says "Accelerator" (or "Accelerator*") at the bottom right when it uses
  the card. `-a` makes it fail without the card instead of emulating the processor
  in software.
- The first start makes a 20 MB drive C: in `~/pc` with Caldera OpenDOS 7.01. H: is
  the home directory, R: the root directory.
- The PC has 2 MB. `PC_MEMORY_SIZE 16` in `~/pc/.sunpcrc` gives it 16 MB.
- There can be one card, and it cannot be migrated.
- DOS waits for a key in a loop, so an open window keeps a second host core busy.

No documentation of the card is known. `hw/sbus/sunpc.c` is what Sun's driver and
program need; the 5x86 is 86Box's interpreter (`hw/sbus/sunpc86/README`).

## USB

No SBus USB card ever existed. `sun-ehci-sbus` (USB 2.0) and `sun-ohci-sbus` (USB 1.1)
are invented ones that Sun's own, unchanged USB drivers accept, for a mouse with a wheel
and for disks. They work in the Ultra 2 and in sun4m machines:

```sh
-device sun-ehci-sbus,id=usb \
    -device usb-mouse,bus=usb.0 \
    -drive file=stick.img,if=none,id=st,format=raw -device usb-storage,bus=usb.0,drive=st
```

- Sun's `ohci` and `usba10_ehci` are PCI drivers. The first registers of the card's
  node look like the configuration space of a PCI card, the controller comes second, and
  `compatible` is what `/etc/driver_aliases` already has for the driver. There is no
  `add_drv` to run.
- The USB 2.0 card has two nodes called `usb`, the EHCI and an OHCI for devices that
  are not fast. QEMU's `usb-mouse` and `usb-storage` are fast ones.
- NeXTSTEP 3.3 and OPENSTEP 4.2 for SPARC have no USB. A driver for the USB 2.0 card,
  `SunEhci`, is kept apart from QEMU, with other drivers for those systems.
- **Disks.** Run `devfsadm` once, find the disk with `ls -l /dev/dsk/*s2 | grep usb`,
  and mount a PC's FAT16 stick with `mount -F pcfs /dev/dsk/c2t0d0s2:c /mnt`. The
  USB 2.0 card reads more than 10 MB/s, the other one 1 MB/s on the Ultra 2 and 0.5
  MB/s on the SS-20.
- **Mouse.** Solaris on the Ultra 2 has one console mouse, OpenBoot's alias `mouse`,
  or else the Sun mouse. With a `usb-mouse` at the start the card's PROM sets the
  alias, so the USB mouse works and the Sun mouse does not. Without one nothing
  changes. `mouse-port=N` sets the alias for a mouse on port N that is not a
  `usb-mouse`.
- **Wheel.** Solaris 9 has it as buttons 4 and 5. Solaris 8 moves and clicks only.
- **sun4m** always takes the Sun mouse. For the USB mouse and its wheel in Solaris 9
  change the entry `IMOUSE` in `/usr/openwin/server/etc/OWconfig`, and restart X:

  ```
  class="XINPUT" name="IMOUSE"
          ddxHandler="ddxSUNWmouse.so.1"
          ddxInitFunc="ddxSUNWmouseProc" dev="/dev/usb/hid0" strmod="usbms";
  ```

- On sun4m the PROM also raises the smallest size in the upper half of
  `burst-sizes` of the bus to 16 bytes, or 32 for EHCI. Solaris aligns DMA memory to
  it, Sun's `ohci` asks for nothing itself, and with 8 bytes the kernel panicked.
- USB disks report SCSI-2 on the Ultra 2 and sun4m (`usb-storage`, `scsi_version=2`).
  To later ones Solaris' volume manager sends a write of no blocks, and that panics
  Sun's `scsa2usb`, on every boot once `/dev` has the disk.
- `usb-storage` brings a SCSI bus of its own. Give the other disks theirs, with
  `bus=scsi.0`, or QEMU may look for them on the stick.
- Solaris 2.6 and 7 have no USB. OpenBoot cannot use USB devices itself.

## The machine

| Part | Where | Source |
|---|---|---|
| UPA-to-SBus bridge (SYSIO): IOMMU, streaming buffer, interrupts, two timers | UPA port 0x1f, 0x1fe00000000 | `hw/sparc64/sun4u_sysio.c` |
| Board: OpenBoot, NVRAM, `zs` ports, keyboard, floppy, system controller, auxio, LED | SBus slot 0xf | `hw/sparc64/ultra2.c` |
| FAS366 SCSI (`fas`) | slot 0xe | `hw/scsi/fas366.c` over `esp.c` |
| Happy Meal Ethernet (`hme`), 10/100 | slot 0xe | `hw/net/sunhme-onboard.c` |
| Parallel port (`bpp`), FEPS revision 2.2 | slot 0xe | `hw/char/sun-bpp.c` |
| CS4231 audio | slot 0xd | `hw/audio/cs4231.c` |
| SBus cards, shared with sun4m: slot, PROM, interrupts | slots 0 to 3 | `hw/sbus/sbus_card.c` |
| `hme` and `qfe` cards | | `hw/net/sunhme-sbus.c` |
| `gem`, `le` and `qe` cards | | `hw/net/sungem-sbus.c`, `lance-sbus.c`, `sunqe.c` |
| USB card, over the OHCI model | | `hw/usb/hcd-sbus.c` |
| ISP1000 and SunSwift cards | | `hw/scsi/isp1000.c`, `hw/sbus/sun_swift.c` |
| SunPC card | | `hw/sbus/sunpc.c`, `sunpc86/` |
| cg6 (`-vga cg6`, slot 2, and `-device sun-cg6`) | slots 0 to 3 | `hw/display/cg6.c` |
| Creator3D (`SUNW,ffb`) | UPA port 0x1e | `hw/display/sun_ffb.c`, FCode in `ffb/` |

- Firmware: `pc-bios/ultra2-obp-3.25.bin`, from Sun's flash update patch
  104169-08 (`pc-bios/README`).
- The Creator's FCode (`ffb/ffb.fs`) is LEMU's own, not Sun's.
- Two CPUs leave the reset together on the board and settle through the LED
  register which is the master. Here they are two host threads, so the
  register keeps the order; without that most starts with `-smp 2` failed.

## Installing Solaris

- Boot the DVD with `boot cdrom` and use the installer as usual.
- An install by hand (`boot cdrom -s`, then `pfinstall`) of Solaris 10 leaves
  the fonts out: ten packages (`SUNWxwfnt` and others) run `mkfontdir` from
  `/usr/openwin`, which is not there in the single-user miniroot. X then
  stops with `could not open default font 'fixed'` and the screen stays white.
  `pkgadd` of the packages that have an `!I-Lock!` in `/var/sadm/pkg` puts it
  right.
- While root is logged in on the console Solaris 10 holds the desktop login
  back.

### 24-bit color on the Creator

- Solaris 10 starts X in 24 bits. The others have the 24-bit visuals but start
  with an 8-bit root window, which is Sun's default. Copy
  `/usr/dt/config/Xservers` to `/etc/dt/config/Xservers` and let its last line be

  ```
  :0   Local local_uid@console root /usr/openwin/bin/Xsun :0 -dev /dev/fb defdepth 24 -nobanner
  ```

- With the console on ttya Solaris 8 and 9 make no `/dev/fb` and X does not
  start: leave the console on the screen.
- Solaris 2.6 needs Sun's patch 105703-29 (in the Recommended cluster). Without
  it `dtlogin` takes the X server for dead when the server is ready too soon
  (bug 4239275), and there is no login screen. Patch 106242-03 gives the CDE help
  viewer its colors in 24 bits; without it the pictures are black and white.
- The session (CDE, OpenWindows, GNOME, Java Desktop) is under Options in the
  login screen. 9 and 10 have no `olwm`.

## Debian

The installed system does not boot as the installer leaves it:

- The initramfs lacks the SCSI driver and stops at `(initramfs)`. Add `sun_esp`
  to `/etc/initramfs-tools/modules` and run `update-initramfs -u`, from the
  installer's shell before the restart.
- `/boot` starts at the first block of the disk, so `sda`, `sda1` and `sda3` show
  the same UUID and mounting it fails now and then. Write `/dev/sda1` in
  `/etc/fstab`.
- The installer picks the kernel for one CPU. For two install the four
  `linux-*-sparc64-smp` packages from the CD.
- GRUB tries every OpenBoot device alias, which takes about a minute, and does not
  get past an empty CD drive for many minutes. To have no drive, give the disk as
  `-drive if=none,id=disk0,... -device scsi-hd,drive=disk0,scsi-id=0`.

Neither X nor the sound tools are in the default install:

- Sound: `alsa-utils` and the packages it needs are on the CD. The volume starts
  at 0 and muted: `amixer sset PCM 100% unmute`. Then `aplay file.wav`.
- X: the packages come from the network (`xserver-xorg-core`,
  `xserver-xorg-input-libinput`, `xinit`, `xterm`, a desktop). Debian has no
  driver for the Creator, and `fbdev` can't take its place: the kernel gives it
  the size 0 for the screen, and the start of `/dev/fb0` is the card's window for
  red only. Build X.Org's driver, which needs no changes, with `gcc`, `make`,
  `pkgconf`, `xserver-xorg-dev` and `x11proto-dev`:

  ```
  tar xf xf86-video-sunffb-1.2.3.tar.xz && cd xf86-video-sunffb-1.2.3
  ./configure --prefix=/usr --disable-xaa && make
  install -m755 src/.libs/sunffb_drv.so /usr/lib/xorg/modules/drivers/
  ```

  X then finds the card by itself, in 24-bit. Start it with the console on the
  screen: with the console on ttya the Creator stays dark.
- `xeyes` crashes the X server in about every second start, as on OpenBSD and for
  the same reason. A real SPARC would stop there too.
- Xfce ends right after it starts: `libXpresent` stores 64 bits at an address
  that is a multiple of 4 only, which ends `xfwm4`, and `xfce4-session` crashes
  when it restarts it. Turn that use off once, as the user who runs Xfce:
  `xfconf-query -c xfwm4 -p /general/vblank_mode -n -t string -s off`.
- An `apt-get install` may bring a newer kernel for one CPU, and GRUB starts that
  one. For two CPUs install the `-smp` package of the same version too.

## NetBSD and OpenBSD

The X sets are on the install CDs (`xbase`, `xfont`, `xserver` and `xetc`;
`xbase`, `xfont`, `xserv` and `xshare`). Unpacked by hand on OpenBSD they need
`ldconfig /usr/lib /usr/X11R6/lib /usr/local/lib` once. Log in on the screen and
start X there: with the console on ttya the Creator stays dark, and NetBSD's X
finds no console.

NetBSD 11.1 needs nothing else, for X or for sound. OpenBSD 8.0 does; these
are faults of its own, found in its code:

- X hangs on the Creator with its `sunffb` driver: `xf86MapSbusMem()` in the
  Xorg of the CD passes the offset to `mmap()` as the address, and all windows of
  the card are then the same one. Use the plain driver, in `/etc/X11/xorg.conf`:

  ```
  Section "Device"
      Identifier "creator"
      Driver "wsfb"
  EndSection
  ```
- `xeyes` crashes the X server in every second start or so: `proc_present_pixmap`
  loads 64 bits from an address that is a multiple of 4 only.
- `sndiod` hangs: it opens the chip to play and record, and when the driver
  starts recording it turns the playback DMA off. Turn it off (`rcctl disable
  sndiod`, restart) and write to `/dev/audio0`, 16-bit big endian, 48 kHz, stereo.
- After a program asked for a format the chip has not, such as `aucat -f rsnd/0`,
  opening the device gives `Invalid argument`: `audioctl encoding=s16be rate=48000
  play.channels=2`.

## FreeBSD

12.4 is the last release for sparc64. The images are in the FreeBSD archive, under
`old-releases/sparc64/sparc64/ISO-IMAGES/12.4`.

- By hand from the CD's shell (Shell in the first menu): `gpart create -s VTOC8 da0`, a
  `freebsd-ufs` and a `freebsd-swap` partition, `gpart bootcode -p /boot/boot1 da0`,
  `newfs -U /dev/da0a`, then unpack `kernel.txz` and `base.txz` from `/usr/freebsd-dist`.
- Sound: `snd_audiocs_load="YES"` in `/boot/loader.conf`. The volume starts at 75;
  `mixer pcm 100` is full.
- There is no X on the CD, and FreeBSD no longer has the sparc64 driver for the Creator
  in its ports.

## Tested

On an Apple M-series Mac:

| | 2.6 5/98 | 7 11/99 | 8 2/04 | 9 | 10 1/13 |
|---|---|---|---|---|---|
| Install from CD or DVD, boot from disk | yes | yes | yes | yes | yes |
| Two CPUs | login screen | login screen | yes, with four tar and compress jobs | login | login |
| Creator in 24 bits: CDE | yes | yes | yes | yes | yes |
| Creator in 24 bits: other desktop | OpenWindows | OpenWindows | OpenWindows | GNOME 2.0 | Java Desktop |
| cg6: login and desktop | no | no | yes | no | no |
| Network (`hme`, user mode) | yes | yes | yes | yes | yes |
| Sound | not tried | not tried | yes (played to a WAV file) | device found | device found |

"no" for the cg6 is not tried.

- The disks were installed by hand from the DVD's shell, as above; the
  installer's own screens were not gone through.
- 24-bit color, on each desktop in the table: a picture with 65,536 colors has no
  wrong pixel, and the screen is the same before and after a full redraw but for
  the pointer, clocks, meters and animations. An 8-bit window with its own 256
  colors is right too; in OpenWindows it has them only with the pointer in it, as
  `olwm` does it. In CDE also menus and moving windows.
- Once, in OpenWindows on 2.6, the window of a killed `ico` stayed, in the X
  server's list too. 11 more tries did not show it. Not explained.
- Solaris 2.6 and 7 wait for the Creator's vertical retrace interrupt when X
  starts. Without it the screen stayed dark.
- A restart from Solaris on the Creator used to stop in OpenBoot with a dark
  screen: it waits for "all sent" in the serial port's RR1, which a reset cleared.
- Floppy, 1.44 MB: Solaris 2.6 to 10, NetBSD, OpenBSD and Debian read an
  image, get another one with `change`, and write it; both match byte for byte.
  On 2.6, 7, 8 and 9 also `fdformat`, and a UFS made with `newfs`. OpenBoot's
  `test floppy` succeeds. FreeBSD has no driver for this drive.
- The pointer on the Creator: black with a white outline. The outline was black
  too, because the mask's plane alone took color 0, which Solaris never sets.
- OPENSTEP for Solaris (24-bit windows on an 8-bit desktop) on Solaris 10:
  dragging a window left cyan edges and pieces of old places until it stopped.
  X copies the window IDs first and the colors 15 ms or more later, 8 bytes at a
  time; a card is much faster. The screen now keeps the last complete picture
  in the meantime, for 100 ms at most without progress. Of 71 screens taken
  during a drag none had cyan and 67 no trace of the old place.
- NVRAM file: a variable set in Solaris is there at the next start.
- `migrate` to a file and back, with Solaris 9 on two CPUs and ttya.
- Over 60 starts with `-smp 2`, up to eight at a time. Before the last fix 2 of
  the first 26 or so stopped in OpenBoot: CPU 0 looked for CPU 1's mark before
  CPU 1 had made it. The LED register now holds CPU 0 back; with CPU 1 slowed
  down on purpose 5 of 5 starts stopped without that and none of 7 with it.
- Interrupt vectors between two CPUs, which carry the TLB flushes: a CPU that is
  slow to take one keeps up to 16 more, and then the sender waits. It used to be
  told NACK, which OpenBSD can miss, so a flush was lost and CPU 1 used a kernel
  stack after it was freed: a panic in about 1 of 13 starts on a busy host.
- OpenBSD 8.0: installs from its CD and boots from disk; disk, network, two CPUs
  (`bsd.mp`), the Creator's console; X on the cg6 and, with `wsfb`, on the
  Creator, with keyboard and mouse; a tone through `/dev/audio0` (see above).
- NetBSD 11.1: installs from its CD and boots from disk; disk, network, two CPUs
  (5 of 5 starts), the Creator's console and the Sun keyboard; accelerated X on
  the Creator, with keyboard and mouse; a tone with `audioplay`.
- FreeBSD 12.4: installed by hand from its CD and boots from disk; disk, network, one
  and two CPUs with four checksum jobs, the Creator's console and the Sun keyboard;
  a tone with the right pitch, length and level.
- FreeBSD runs its kernel at trap level 1 and lets two CPUs share a serial port. That
  showed two faults, both fixed: interrupts held back for the type of an old trap,
  and a reset of the serial port's Tx interrupt that also dropped the next one. With
  either one most starts with `-smp 2` stood still.
- The tones, 440 Hz for 3 s, were played to a WAV file: right pitch and length.
- Debian sparc64 (13.0.0 netinst CD, kernel 7.0.12): installs from its CD and
  boots from disk; disk, network, two CPUs with four checksum jobs, the Creator's
  console and the Sun keyboard. In X with the `sunffb` driver: twm and Xfce, a
  picture with 65,536 colors without a wrong pixel, Sun keyboard and mouse. Test
  tones at 8 to 48 kHz have the right pitch and length, also while X draws. X was
  tried with both kernels, 7.0.12 for two CPUs and 7.3.11 for one.
- Two `hme` cards, in slots 0 and 3, next to the Ethernet on the board: Solaris 2.6
  to 10, NetBSD, OpenBSD, FreeBSD and Debian find them, read 6 MB through each
  without a wrong byte and get every ping back.
- The other SBus cards. Network: 6 MB without a wrong byte and every ping back.
  SCSI: raw writes read back right, and on Solaris a file tree on the card's disk
  has the same checksum as the original.

  | | Solaris 2.6 | 7 | 8 | 9 | 10 | NetBSD | OpenBSD | FreeBSD | Debian |
  |---|---|---|---|---|---|---|---|---|---|
  | `qfe` | yes | yes | yes | yes | yes | yes | yes | yes | yes |
  | `gem` | - | - | yes | yes | yes | yes | yes | yes | - |
  | `le` | yes | yes | yes | yes | - | yes | yes | yes | yes |
  | `qe` | yes | yes | yes | - | - | yes | yes | - | yes |
  | ISP1000 | yes | yes | yes | yes | yes | yes | hangs | yes | no firmware |
  | SunSwift | yes | yes | yes | yes | yes | yes | yes | yes | yes |

  "-" is no driver.
- Solaris 7 with the QuadEthernet stopped once very early in its boot, on a busy
  host. 36 more boots with the card and 36 without did not show it. Not explained.
- USB: Solaris 8 and 9 on the Ultra 2 and the SS-20 read a 3 MB file from a FAT16
  stick without a wrong byte, and a Mac read what Solaris 9 on the SS-20 wrote. The
  mouse: Solaris 8 and 9 on the Ultra 2 and 9 on the SS-20, the wheel in both 9s. The
  SS-20 was booted from the Solaris CDs, not from an installed disk.
- A Creator and two cg6 cards: OpenBoot finds all three and can have its console on
  a cg6; X on the three screens at once in Solaris 8 and 10.
- Eject: OpenBoot, Solaris 2.6, 8 and 10, NetBSD, OpenBSD and Debian. A new
  disk after that was read on Solaris 2.6 and 8 and OpenBSD.
- SunPC on Solaris 2.6: OpenDOS starts and restarts, also after a reset from DOS and
  of the Sun; files copied from H: to C: and back are the same; `mem` with 2 and
  16 MB; a program that draws with the VGA's write modes in 640x480 with 16 colors
  and in 320x200 with 256, and uses the FPU. A counting loop is as fast as on a
  90 MHz 486. Installed as above, it also starts from a CDE login, with one CPU and
  with two.
- cg6 is shared with sun4m: Solaris 8's installer on `-M SS-20 -vga cg6`.
- qtests: `tests/qtest/ultra2-test.c`, `QTEST_QEMU_BINARY=./qemu-system-sparc64
  tests/qtest/ultra2-test`.

## Not there, or not tested

- X on NetBSD with the cg6: only tried with the console on ttya, where it does
  not start.
- Creator: 2D only. No 3D pipeline (OpenGL).
- Floppy: `fdformat` does not clear the image. Booting from a floppy and 720 KB
  images are not tested.
- Sound: recording is not tested.
- Parallel port: Solaris finds it, nothing was printed.
- Other SBus cards than those above.
- USB: Solaris 10, the BSDs and Linux, USB keyboards, sound and network, the host's
  own USB devices (`usb-host`), plugging in while Solaris runs, and migration.
- Booting from a disk or the network on an SBus card: the FCode only describes it.
- The ISP1000 cannot be migrated.
- SunPC: Windows, sound, the network, the floppy drive, serial and parallel ports and
  800x600 or more are not tested. Not on the SS-20 either.
- Bridged networking: not tested.
- The mouse may stay still for its first 50 or so moves after X starts:
  Solaris' `ms` module drops them.
