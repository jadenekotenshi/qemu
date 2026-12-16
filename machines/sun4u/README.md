# sun4u (Ultra 5/10 class)

**TL;DR** `-M sun4u` is an Ultra 5/10 that boots Sun's own OpenBoot 3.31
by default, with POST, as the real machine. Solaris 7, 8, 9 and 10 boot
from disk and CD, with the console on the Rage Pro (`-vga ati`) or on
ttya (`-vga none`). `-bios openbios-sparc64` starts the patched OpenBIOS
([../openbios](../openbios/README.md)) instead, with the older board
layout; `-kernel` always uses OpenBIOS. `-vga ati` gives the Ultra 5/10's
own graphics (an ATI Rage Pro, Solaris `m64`), with CDE. NetBSD boots from
its CD as on QEMU (OpenBIOS).

## Firmware: Sun OpenBoot 3.31 (default)

- The image, `pc-bios/ultra5-obp-3.31.bin`, comes from Sun's flash
  update patch 106121-18 for the Ultra 5/10 (`pc-bios/README`). 1 MB: the
  OpenBoot part, then POST.
- No `-bios`: sun4u loads it if it is there, else OpenBIOS with a
  warning. `-bios openbios-sparc64` picks OpenBIOS, and so does
  `-kernel`: OpenBoot boots what a real Ultra 5 boots, from disk, CD or
  the net.
- Memory in 256 MB sides: `-m 256`, 512, 768 or 1024 (the default): at
  most 1 GB, as an Ultra 10 with four 256 MB DIMMs. OpenBoot 3.31 probes
  no more.
- NVRAM: OpenBoot keeps its variables in the M48T59. Without a file,
  each start gets OpenBoot's own defaults (`diag-switch?` false, boot
  from disk). To keep `setenv` and `nvalias` across starts, give it a
  file (8 KB or more; an empty one is filled at the first start):
  `-drive file=nvram.bin,if=none,id=nv,format=raw -global sysbus-m48t59.drive=nv`.
- `-prom-env name=value` sets an OpenBoot variable for this start:
  `auto-boot?`, `diag-switch?`, `boot-device`, `boot-file`,
  `diag-device`, `boot-command`, `input-device`, `output-device`, and
  others in `sun4u_obp_vars[]` (`hw/sparc64/sun4u.c`). An unknown name
  gives a warning. `-boot d` sets `boot-device` to `cdrom`, `-boot n` to
  `net`.
- `output-device=screen:r1280x1024x76` gives a 1280x1024 screen from the
  `ok` prompt on; Solaris keeps it.
- Console: with a screen, the Sun keyboard (`sun-keyboard=on` or not)
  and the screen. With `-vga none` there is no keyboard either, as on an
  Ultra 5 with nothing plugged in: OpenBoot says `Keyboard not present.
  Using ttya for input and output.` and Solaris uses ttya too.
- Times on an Apple M-series Mac, POST included: to the CDE login
  Solaris 7 and 8 in about 1.5 minutes, Solaris 10 in about 4; Solaris 9
  to the ttya login in about 40 s.

### The board under OpenBoot

OpenBoot knows only the real Ultra 5/10, so sun4u builds that board
when OpenBoot runs (`hw/sparc64/sun4u.c`):

- The ebus as on a real Ultra 5 (prtconf of one): the flash PROM in BAR0,
  and in BAR1 the NVRAM, the PC87332 SuperI/O (floppy, parallel, the
  keyboard and mouse `su` ports), the `se` serial ports (a Siemens SAB
  82532 ESCC2, `hw/char/sab82532.c`: ttya and ttyb), the four ebus DMA
  engines and the power register. The DMA engines move no data: no
  floppy or parallel port transfers, and no audio (`SUNW,CS4231` has
  no registers).
- The Rage Pro at `pci@1,1` device 2, also for `-vga std`. The INOs as
  the board wires them (`ultra5-irqs` of the sabre): the Rage Pro 0x0f,
  devices 1 to 4 of `pci@1` from 0x10. Cards on `pci@1` take devices 1
  to 4.
- The CPU's `%tick` at 360 MHz: OpenBoot looks the measured speed up in
  a table of the parts Sun sold.

### What OpenBoot and Solaris needed

| Symptom | Fix |
|---|---|
| `probe-ide` found no drives, `boot disk` failed | the cmd646 keeps BSY while SRST is held (`srst-busy`); OpenBoot looks for drives that way |
| Solaris 10's boot archive took minutes: OpenBoot reads one sector per command and waits 1 ms (8 ms on TCG) at each BSY | 64 KB read-ahead, read at once (`sync-pio` of the cmd646) |
| `reset-all`: `Data Access Error` | the M48T59 takes 8-byte accesses |
| `prom_version_check: improperly formatted version property` | SPARC V9 `sll` shifts all 64 bits (QEMU dropped the upper half) |
| every start: `Incorrect configuration checksum`, then a net boot | the NVRAM gets OpenBoot's defaults and checksum |
| `pcipsy0: SERR asserted on pci bus` | the sabre's error bits are write-1-to-clear |
| Xsun hung in `ati_ioctl_cmap`: no CDE | the Rage Pro's INO (0x0f) |
| a CD boot hung at `Configuring /dev and /devices`: `fd` reset the floppy's ebus DMA engine and waited for its interrupt bit | the ebus DMA engines: the device's interrupt shows in the CSR |
| Solaris 10: `pcipsy0: spurious interrupt from ino 0x27`, then `ino 0x27 blocked` | the floppy's interrupt goes to the sabre through its DMA engine, only with the engine's INT_EN |
| ttya: Solaris's output lost characters, no input | the ESCC2's FIFOs take any address in 0x00-0x1f; with no screen, no keyboard |

- Still missing: the power button (`system_powerdown`) does nothing;
  `init 5` powers off.
- Tested: Solaris 7 11/99, 8 2/04, 9 9/05 HW and 10 1/13 from disk to
  the CDE or JDS login on the screen, Solaris 9 also with `-vga none`
  on ttya, and the Solaris 7 CD to its installer.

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

## Solaris on OpenBIOS (`-bios openbios-sparc64`)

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
- Keyboard and mouse (OpenBIOS; under OpenBoot they are always Sun
  ones): `-M sun4u,sun-keyboard=on` puts a Sun type 5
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
