# sun4u (Ultra 5/10 class)

**TL;DR** `-M sun4u` with a patched OpenBIOS
([../openbios](../openbios/README.md)). LEMU fixes the interrupt status of
the built-in IDE controller, which Solaris 10 needs, and two things
Solaris 7 needs: IDE commands while data waits, and the hme's PHY polling.
`-vga ati` gives the Ultra 5/10's own graphics (an ATI Rage Pro, Solaris
`m64`), with CDE. NetBSD boots from its CD as on QEMU.

## IDE interrupt status (cmd646)

- The cmd646 latches a drive's interrupt in its status bits (`MRDMODE`,
  mirrored in `CFR` and `ARTTIM23`) until the driver writes 1 to clear
  them. QEMU cleared them as soon as the drive dropped its interrupt line,
  which it does when the driver reads the drive's status.
- Solaris 10's `ata` driver reads the status first and then looks at the
  bits, so it printed `WARNING: Interrupt not seen after set_features` for
  every IDE device.
- LEMU keeps the bits until they are cleared (`hw/ide/cmd646.c`). The PCI
  interrupt line still follows the drive: driving it from the bits instead
  hangs Linux and OpenBSD, which never clear them.

## Testing

- `tests/qtest/sun4u-cmd646-test.c` checks the bits and the line through
  the sabre. In a build with `sparc64-softmmu`:
  `QTEST_QEMU_BINARY=./qemu-system-sparc64 tests/qtest/sun4u-cmd646-test`
- `tests/functional/sparc64/test_netbsd.py` boots the NetBSD 11.1 CD from
  `ide-cd,bus=ide.1,unit=0` to the installer:
  `make check-functional-sparc64`.

## Solaris

Solaris also needs OpenBIOS fixes on sun4u: the virtual memory list, the
CPU's cache properties, the names of the PCI and ebus nodes, IDE drives
under their controller and more. `pc-bios/openbios-sparc64` is built with
them; [../openbios/README.md](../openbios/README.md) lists each patch with
the guest and the symptom it fixes. With QEMU's own image, Solaris panics
early in boot (`no nucleus hblk8 to allocate`, `BOP_ALLOC failed` or `VAC
too big!`).

## Solaris 7

- IDE: Solaris 7's `ata` driver sends IDENTIFY, reads the status but not
  the data, then sends the next command. QEMU ignores a command while data
  waits (DRQ), so each disk took two `timeout: abort request` messages and
  over a minute to probe. sun4u turns on the `cmd-during-drq` property of
  `ide-hd` (as the UnixWare 1.0 guests do on `pc`): the new command ends
  the old transfer.
- Network: the `hme` driver polls the PHY's status through the MIF and
  reads it from the upper half of the MIF status register. QEMU left it
  zero, so Solaris logged `Using Internal Transceiver` and `Link Up` every
  38 seconds. `hw/net/sunhme.c` now puts the polled register there.
- 64-bit kernel: OpenBIOS patch 0044. Without it the 64-bit kernel
  panicked with `map_prom: mapping conflict`; the 32-bit one
  (`-prom-env 'boot-file=kernel/unix'`) booted.
- Power button: OpenBIOS patch 0045 gives the power node its interrupt.
  Without it Solaris 7 printed `get_intrspec: Cannot match 14.7240.1`,
  and Solaris 10 (8 and 9 too, likely) asked init to power off at boot
  (`Power off requested from power button or SC`).
- Still logged at boot, harmless: `Out of range register specification
  from device node <8042>` and `kd_attach regs map setup 2nd failed`.

## Graphics (`-vga ati`)

- `-vga ati` puts an ATI Rage Pro (`hw/display/ati_rage_pro.c`) where the
  Ultra 5/10 has it: `/pci@1f,0/pci@1,1/SUNW,m64B@2`. Its expansion ROM
  holds FCode ([m64](m64/README.md)); OpenBIOS patch 0046 runs it, so the
  OpenBIOS console shows on the card at 1152x900.
- Solaris 7 11/99, 8 and 9 have the `m64` driver (`SUNWm64`, `SUNWm64x`,
  `SUNWm64xr`, `SUNWm64cf`, `SUNWm64w`). Solaris 7 installs it always,
  Solaris 8 and 9 only when the card is there. On a disk installed
  without it, add them from the install DVD with `pkgadd`, then
  `touch /reconfigure` and reboot:
  `m64#0: 1152x900, 4M mappable` and `/dev/fbs/m640`.
- Keyboard and mouse: `-M sun4u,sun-keyboard=on` puts a Sun type 5
  keyboard and a Sun mouse on two 16550 `su` ports of the ebus, as on an
  Ultra 5/10, instead of the 8042 (`chardev/sunkbd.c`, OpenBIOS patch
  0047). Solaris takes them as its console keyboard and mouse, and Xsun
  uses them. Leave out USB mice then: a USB mouse takes the host's mouse.
- Console: with `-vga ati` and `sun-keyboard=on` it is on the card: the
  `ok` prompt, the boot messages, the console login, then CDE. Without
  `sun-keyboard`, keep the console on ttya (`-prom-env
  input-device=ttya -prom-env output-device=ttya`): Solaris 8 looks for
  the console keyboard on the 8042, has no driver for it
  (`consconfig_util_openvp failed: err 6`), and panics when a USB keyboard
  attaches later.
- USB instead, with the console on ttya:
  `-device pci-ohci,id=usb -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0`.
  Solaris attaches USB devices only on a reconfigure boot, so a boot
  script has to do it before dtlogin: `devfsadm -i ohci; devfsadm -i hid`.
- CDE on the card: `/etc/dt/config/Xservers` with
  `:0 Local local_uid@console root /usr/openwin/bin/Xsun :0 -dev /dev/fbs/m640 -nobanner`.
  `@console` lets root log in there with `CONSOLE=/dev/console` kept in
  `/etc/default/login`.
- The same disk with and without the card: the reconfigure boot with the
  card makes `/dev/fb`, and dtlogin starts X whenever `/dev/fb` is there.
  A boot script such as `/etc/rc2.d/S98lemugfx` handles both: if
  `prtconf -D` shows `driver name: m64`, it attaches the USB devices
  when `prtconf` shows a `usb` node, makes `/dev/fb` and copies an
  `Xservers.m64` to `Xservers`; otherwise it removes both, and dtlogin
  stays off as without the card.
- Memory: 4 MB, as an Ultra 5/10 or a PGX24, by default: 8 bits a
  pixel. `-global ati-rage-pro.vram-mb=8` fits 8 MB, as Sun's
  PGX64: then `m64config -res 1280x1024x76 -depth 24` gives Xsun 24 bits
  a pixel (one TrueColor visual) at 1280x1024. Programs drawn with cairo
  (Firefox 3 and later, GNOME) need it: at 8 bits their colours are
  wrong. Old programs that want an 8-bit visual (Axene Office) do not
  start at 24 bits.
- Xsun takes more than 30 s to start at 24 bits, longer than dtlogin
  waits: `Dtlogin.openTimeout: 180` in `/etc/dt/config/Xconfig` (a copy of
  `/usr/dt/config/Xconfig`). Without it dtlogin gives up ("Server open
  attempt failed") and the console login comes back.
- Solaris 10 1/13 (`SUNWm64*` is in its Entire group) works as installed:
  dtlogin starts Xsun on `/dev/fb`, and the Java Desktop System and CDE
  run. `m64config` needs `/dev/fbs/m640`: `devfsadm -i m64` makes it.
- Solaris 10 boots to the login in about 4 minutes on an Apple M-series
  Mac. Before two fixes it took 7: OpenBIOS read the 96 MB boot archive
  in 78 s, 1 ms at a time (now 24 s, patch 0048), and at each context
  switch Solaris replaces a locked 4 MB TLB entry (its TSB), which QEMU
  flushed as 512 single pages (now one range flush). The screen shows
  nothing between the `exception -13` line (the kernel's Forth debugger
  words, which OpenBIOS lacks; harmless) and the login.
- Tested: Solaris 7 11/99, 8 2/04 and 9 9/05 HW to the CDE desktop, 8 bit,
  1152x900, with the console on the card and the Sun keyboard and mouse;
  Solaris 8 and 9 also with USB ones. Solaris 10 1/13 at 1280x1024, 8 and
  24 bits, with the Java Desktop System.
