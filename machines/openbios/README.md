# OpenBIOS for sun4m, sun4u, sun4v and the Power Macs

**TL;DR** `pc-bios/openbios-sparc32`, `pc-bios/openbios-sparc64` and
`pc-bios/openbios-sun4v` are built from OpenBIOS at the commit of
`roms/openbios` with the patches in
[patches/](patches). On sun4m they fix the default disk boot on the
SPARCstation 5, Stop-A in a running guest, the boot of Solaris 2.3 and 2.4,
the console bell under Solaris and SunOS, the sound card's interrupt on the
SS-5 and SS-4, and Linux and NetBSD on the LX and the Voyager. On sun4u
they give Solaris 2.5.1 to 10, illumos, FreeBSD and OpenBSD what they need
from the firmware, a reboot from the guest, and RAM above 4 GB.
`pc-bios/openbios-ppc` has one patch, for the PMU's ADB on mac99.
[build.sh](build.sh) makes the images again.

## What the patches fix

The sparc32 image has the patches whose names have none of `-sparc64-`,
`-sun4v-` and `-ppc-`. The sparc64 image has all but the `-sun4v-` and
`-ppc-` ones, the sun4v image only the `-sun4v-` ones and the ppc image only
the `-ppc-` ones.

### sun4m

| Patch | Guest and symptom |
|---|---|
| 0001 esp: a selection timeout is no device | All guests: every empty SCSI target was listed as a device of type `UNKNOWN`, the disk on target 3 got only `disk3`, there was no `disk` alias, and the default boot (`disk:a disk`) failed with `No valid state has been set by load or init-program` |
| 0008 op_enter enters the prompt | Solaris and SunOS: Stop-A (L1-A), or a break on Solaris's serial console, turned the machine off (`abort, power off`). It now stops at the prompt, `go` resumes the guest, `boot` resets first |
| 0018 cs4231 `intr` 9 | Sound on the SS-5: the codec's node had `interrupts` 5 (SBus level 5, processor level 9) and `intr` 5 (processor level 5), so Solaris and SunOS 4 waited at different levels. It now gives level 9, as the SS-5's own PROM does |
| 0019 OBP words of the Solaris 2.1 to 2.4 boot block | The boot block of those releases is FCode that looks up words of the OpenBoot 2.x PROMs by name. It printed `(is ?` and stopped with `Unhandled Exception 0x00000009` |
| 0020 Forth heap inside the firmware's range | Solaris 2.3 and 2.4: `panic - kernel: can't remove OBP hole`. The heap was mapped right below `0xffd00000`, outside the range a Sun PROM keeps to |
| 0021 node 0 is the root node | Solaris 2.3: a data fault at `0xfffff000` right after its banner. The romvec's property operations answered -1 for node 0 |
| 0022 romvec calls with interrupts masked | Solaris 2.4: a data fault at address 0 in the firmware in two of four boots. An interrupt during a romvec call entered the Forth engine a second time |
| 0023 client: `call-method` with no return cells | A client that passes `nret` 0 had the cell after its argument array overwritten. Found with OpenBSD 8.0 on sun4u; generic code that sparc32 runs too |
| 0026 fb8: the screen blink ends | Solaris 2.x and SunOS 4.1.4 on a frame buffer console: on the first BEL the screen stayed inverted and the console hung. The blink waited on a counter that stands still once the guest has its own trap table |
| 0027 no APC node on the LX and the Voyager | Linux on `-M LX` and `-M Voyager` crashed the first time the CPU went idle (`Trap 0x07 ... while interrupts disabled`): its apc driver took the node of a chip those machines don't have |
| 0028 `dma` and `lebuffer` on the SPARCserver 600MP | SunOS 4.1.2 on `-M SS-600MP`: it found no disk and no network interface. It knows the 600MP's SCSI only under a DMA node named `dma` and its lance only under an `lebuffer`; OpenBIOS gave the machine the SS-10's `espdma` and `ledma`. The other machines keep those |
| 0029 no CS4231 node where there is no codec | NetBSD 9.3 on `-M LX` panicked while it attached `audiocs0`. The node is now only on the SS-5 and the SS-4, the APC node only where QEMU has one |
| 0034 cs4231 `intr` 0x39 | Linux on the SS-5: it read `intr` 9 as software interrupt 9 and left SBus level 5 masked, so playback stopped after the first buffer (`EIO`). `0x39` is an SBus interrupt at level 9, as the Sun PROM encodes it |
| 0040 SRMMU tables from chunks of a larger heap | Solaris with 1 GB or more on the SS-20: `out of malloc memory (28)!`, then a kernel write fault in the firmware. Each 256-byte table took 512 bytes of a 256K heap |
| 0052 a DBRI node on the SS-10 and the SS-20 | Sound on the SS-10 and the SS-20 under OpenBIOS: Solaris, SunOS 4, NetBSD and Linux found no sound chip, since they know the DBRI only by its node and OpenBIOS made none. It now makes `SUNW,DBRIe` with the `reg`, `intr` and `interrupts` that Sun's 2.25 PROMs give it, in slot e on the SS-20 and in slot f on the SS-10 |

### sun4u

| Patch | Guest and symptom |
|---|---|
| 0003 sparc64: whole virtual space available | sun4u, Solaris 8 to 10: `/virtual-memory` `available` ended at `0xff000000`. Solaris 10 panicked with `no nucleus hblk8 to allocate`, Solaris 8 and 9 with `BOP_ALLOC failed` |
| 0004 sparc64: I-cache size in the CPU node | sun4u, Solaris 9: the CPU node gave the E-cache (1 MB, 64-byte lines) as the I-cache; `VAC too big!` |
| 0005 sparc64: no active package after preopen | sun4u, Solaris 10: `/chosen` stayed the active package at the prompt and for client programs, so `' unix-tte is va>tte-data` failed (`exception -13`) |
| 0006 client: no `forth` constant | `11 constant forth` hid the FORTH vocabulary; `only forth also definitions` left 0x11 on the stack. Generic code, tested on sun4u only |
| 0007 fcode: defining words consume `instance` | an FCode program that used `instance` left the flag set, and the next Forth `defer` became an instance word; Solaris 10 crashed in `@`. Generic code, tested on sun4u only |
| 0009 sparc64: UPA and ebus names like OBP | sun4u, Solaris 10: the sabre was `pci@1fe,0` and the ebus children `su@0`, `8042@0`, ...; OBP names them `pci@1f,0` and `su@14,3f8`. Solaris found no console and its installer took no input on ttya |
| 0010 pathres: interposed package gets my-unit | `my-unit` of the disk-label package on a device was 0 0. NetBSD's ofwboot reads the boot device's target with it; with 0011 alone NetBSD rooted on `wd0` instead of `cd0`. Generic code, tested on sun4u only |
| 0011 sparc64: IDE drives under the controller | sun4u, Solaris 10: drives were in a node per channel (`ide@3/ide@1/cdrom@0`). OBP has `ide@3/disk@0,0` and `ide@3/cdrom@2,0` (target = 2 x channel + unit) with `compatible` `ide-disk`/`ide-cdrom`. The installer refused its DVD and the installed disk did not mount root |
| 0013 ofmem: upper bits in align_ptr() | sun4u with more than about 4.3 GB: the firmware's heap (at the top of RAM) lost the upper bits of its physical address, and OpenBIOS stopped before its banner (`Unhandled Exception 0x0000000000000030`, with 8 GB `out of malloc memory (28)!`). Generic code, tested on sun4u only |
| 0014 ofmem: claim where the 1:1 virtual range is free | sun4u with 4 GB: a client `claim` with an alignment took the top of RAM, inside the firmware's own virtual range, and failed; NetBSD stopped with `panic: Can't claim two pages of memory.` Generic code, tested on sun4u only |
| 0015 sparc64: whole physical address in phys.lo | sun4u with more than 4 GB: `claim`, `SUNW,retain` and `translate` cut phys.lo to 32 bits, which 64-bit NetBSD and Solaris read alone. NetBSD's kernel pages were not where it believed, and it panicked under memory pressure (`illegal instruction`) |
| 0016 sparc64: client interface with interrupts off | sun4u, illumos (Tribblix) and Solaris 10: an interrupt in the middle of the client interface's register window walk ran the client's trap handler on a wrong window: in four of seven boots of the Tribblix live CD, an endless window spill or `bad stack overflow at TL 2` |
| 0017 fcode: xa+ and xa1+ in the 64-bit table | sun4u, illumos: two missing entries shifted every 64-bit FCode token from 0x24a on (`xlsplit` ran `xwflips`); the ZFS boot block of a Tribblix disk crashed (`Unhandled Exception 0x0000000000000030`). Generic code, tested on sun4u only |
| 0024 ofmem: whole pages in `/memory` `available` | sun4u, Solaris 7, 8 and 9: `panic: boot_alloc: pp is NULL or free` (7: `kmem_getpages: pp is NULL or free`). The list had entries that start inside a page; OBP lists whole pages |
| 0025 sparc64: no ebus floppy node | sun4u, Solaris 9: the first boot after an install crashed in the `fd` driver (`BAD TRAP: type=31`). The `fdthree` node had a zero-sized `reg`; QEMU has no such floppy controller |
| 0030 sparc64: the `boot` service resets the machine | sun4u, all guests: a reboot from the guest ended in `prom_reboot: reboot call returned!` (Solaris) or `Reboot failed!` (Linux). The machine now resets, with the CPU state and the RAM as after a power-on |
| 0031 sparc64: `init-program` for code at load-base, and `?go` | sun4u, Solaris 2.5.1 and 2.6: the boot block stopped with `?go:` and `byte-load: exception caught!` |
| 0032 sparc64: interrupts stay off in the MMU miss handlers | sun4u, FreeBSD 12.4: the machine stayed on after `shutdown -p`, at 100% of a host core |
| 0033 sparc64: trap state of TL 4 to 1 | sun4u, FreeBSD 12.4: `panic: trap: fast instruction access mmu miss (kernel)` on every reboot and every `ofwdump` |
| 0035 sparc64: a `kdmouse` child of the 8042, with `ps2-mouse?` | sun4u, Linux: no PS/2 keyboard, since its probe wants a mouse child. Off by default (`-prom-env 'ps2-mouse?=true'`): Linux 3.2 panics when the probe succeeds |
| 0036 sparc64: the sabre's 64-bit memory space in `ranges` | sun4u, Solaris 2.6: `Cannot assemble drivers for root`. Its pci driver refuses a `ranges` with fewer than four entries |
| 0037 sparc64: `aligned-allocator` in `/openprom` | sun4u, Solaris 2.5.1: `Unhandled Exception 0x30` before the banner |
| 0038 sparc64: no lock bit in `translations` | sun4u, Solaris 2.5.1: `map_prom: locked translation is not global` |
| 0039 sparc64: the root node is `SUNW,Ultra-5_10` | sun4u, Solaris 2.6: the installed system stopped with `krtld: error during initial load/link phase`. The installer adds the UltraSPARC-IIi packages by the root node's name |
| 0041 sparc64: the bootspec of a reboot | sun4u: `reboot -- disk:b` (Solaris 8's installer), `reboot -- -s` and `reboot -- netbsd` booted the default device without the arguments |
| 0042 sparc64: an interrupt for each port of the 8042 | sun4u, NetBSD 11.1 on a VGA console: no keyboard (`pckbc0 ... no intr 1`) once the root node has OBP's name (0039) |
| 0044 sparc64: released memory is cleared | sun4u, Solaris 7 64-bit: `panic: map_prom: mapping conflict`. The boot block reads UFS inodes into memory it claims and releases; the kernel takes that memory for its hme blocks without clearing it and read a stale inode as a valid TTE. Free memory is now zero, as after power-on |
| 0045 sparc64: an interrupt for the ebus power node | sun4u: the ebus `interrupt-map` had no entry for the power node. Solaris 7 did not attach its power driver (`get_intrspec: Cannot match 14.7240.1`); Solaris 10 took another interrupt for the button and asked init to power off (`Power off requested from power button or SC`). It now gets the sabre's power fail INO 0x25, as on an Ultra 5/10; QEMU never raises it |
| 0046 sparc64: the FCode in a display card's ROM | sun4u with `-vga ati` (the Ultra 5/10's Rage Pro): OpenBIOS ran only its own VGA FCode, said `Cannot manage` other cards, and had no screen. It now runs the FCode of a card's expansion ROM, as OpenBoot does, and gives it what it needs: the PCI binding's `config-*` words, `map-in` and `map-out` on the bus nodes, working `rb@` to `rl!`, the right bus number in `my-space` behind a bridge, whole cells from `my-address`, and an `fb8-install` that takes the card's own mode |
| 0047 sparc64: a Sun keyboard and mouse on two su ports | sun4u with `-vga ati`: the console keyboard was the 8042, for which Solaris 8 has no driver (`consconfig_util_openvp failed: err 6`, then a panic when a USB keyboard attached). With `-M sun4u,sun-keyboard=on` QEMU puts a Sun keyboard and mouse on two 16550s at I/O 0x3e8 and 0x2e8 and says so in fw_cfg (`FW_CFG_ARCH_LOCAL + 3`): the ebus gets `su` nodes with the `keyboard` and `mouse` properties, their interrupts (INOs 0x29, 0x2a) and aliases, as on an Ultra 5/10, and no 8042. The keyboard node reads Sun key codes at the `ok` prompt |
| 0048 sparc64: the ide status every 10 us | sun4u, Solaris 10 on the IDE disk: 78 s at `Evaluating FCode...` before the kernel started. The boot block reads the 96 MB boot archive through `read-blocks`, and the driver waited 1 ms each time the drive was busy, which it is between the sectors of a read. It now polls every 10 us, for the same 5 s timeout: 24 s |
| 0049 sparc64: the tick compare stops when the client takes the trap table | sun4u, NetBSD 11.1: a panic early in the boot now and then (`data fault ... addr=0`, `tt=4e`). The firmware left its 100 Hz `%tick_cmpr` clock enabled; NetBSD zeroes `%tick`, and the level 14 interrupt at the old compare value could come before NetBSD had its handler, a window of about 13 ms. The compare is now disabled and a pending tick interrupt cleared in `SUNW,set-trap-table`, as OpenBoot 3.31 does |
| 0057 sparc64: each sunhme has its `local-mac-address` | sun4u with a second sunhme: Solaris's and NetBSD's `hme` gave both cards the machine's address, since the card's node had no address of its own. The node now gets `local-mac-address` from the card's MAC address registers, which QEMU's sunhme keeps over a reset, and `/options` gets `local-mac-address?`, false by default as on an Ultra 5/10: `-prom-env 'local-mac-address?=true'` makes the guests use the cards' own addresses |

### sun4v

| Patch | What it is |
|---|---|
| 0043 sun4v: the sun4v-ldom architecture | The firmware of `-M sun4v-ldom`, by Tiago Costa (gitlab.com/tdcosta100/qemu_openbios, branch `sun4v-ldom`, commit `b35594d7`). It is built alone on OpenBIOS into `pc-bios/openbios-sun4v`, as its author tested it; the sparc32 and sparc64 images don't take it |

### ppc

| Patch | Guest and symptom |
|---|---|
| 0053 ppc: a PMU ADB reply laid out as an autopoll packet | Mac OS 9.2.2 on `-M mac99,via=pmu-adb`: the mouse did not move, and "Apple Monitor Plugins did not load completely". QEMU's PMU answered an ADB command with its own layout (0x01, the length, the bytes), and Mac OS read the mouse's handler ID one byte off. QEMU now answers as a real PMU does (`hw/misc/macio/pmu.c`), and OpenBIOS reads that. One without the other: OpenBIOS crashes on the ADB probe, or Mac OS has no mouse |

Each patch header has the details. 0018 and 0034 go with the QEMU change
that raises the SS-5's CS4231 at SBus level 5 (`hw/sparc/sun4m.c`). One
without the other leaves SunOS 4 and Linux without the codec's interrupt.

The numbers and file names match another tree that carries the same
patches, and later patches keep their numbers from there. The gaps:

- **0002**, the cg3's FCode ROM for screens of any size, is
  [../sun4m/cgthree/cgthree.fs](../sun4m/cgthree/README.md) in LEMU.
- **0012** was dropped; 0030 replaces it.

## Rebuild

```sh
machines/openbios/build.sh
```

It clones OpenBIOS from the URL of `roms/openbios` in `.gitmodules`, checks
out the commit `roms/openbios` points at (the submodule need not be checked
out), applies the patches and builds in a `debian:13` container with
`gcc-sparc64-linux-gnu`, `gcc-powerpc-linux-gnu`, `fcode-utils` and
`xsltproc`, then writes `pc-bios/openbios-sparc32`,
`pc-bios/openbios-sparc64`, `pc-bios/openbios-sun4v` and
`pc-bios/openbios-ppc` and prints their SHA-256. `build.sh sparc32`,
`build.sh sparc64`, `build.sh sun4v` or `build.sh ppc` builds one of them.

- The sparc32 build takes the patches whose names don't have `-sparc64-`.
  0006, 0007, 0010, 0013, 0014 and 0017 change generic code that sparc32
  runs too, but were tested on sun4u only, so they are named `-sparc64-`.
- The sparc32 build gets `../sun4m/cgthree/cgthree.fs` as `drivers/cgthree.fs`, and
  the script says whether the `QEMU,cgthree.bin` it makes is the same as
  `pc-bios/QEMU,cgthree.bin`. It does not write it;
  `../sun4m/cgthree/build.sh` does.
- The sun4v build takes only the `-sun4v-` patches, on plain OpenBIOS.
  `-M sun4v-ldom` loads `pc-bios/openbios-sun4v` as an ELF file.
- The ppc build is QEMU's `openbios-qemu.elf` with the `-ppc-` patches.
  `g3beige`, `mac99` and `prep` load it.
- Without network in the container, give it a clone:
  `OPENBIOS_IMAGE=builder OPENBIOS_GIT=/w/openbios.git DOCKER_ARGS="-v vol:/w"`,
  where `vol` holds the clone and `builder` has the tools.

The images are not byte for byte reproducible: they hold their build date
(`Welcome to OpenBIOS v1.1 built on ...`).

When `roms/openbios` moves to a new commit, check that the patches still
apply and run the tests below.

## Testing

- `tests/functional/sparc/test_openbios.py` stops at the OpenBIOS prompt on
  the serial console and checks the device tree there: no device on an empty
  SCSI target and the `disk` alias (0001), the codec's `intr` (0018, 0034),
  the slot 4 nodes per machine (0027, 0029) and the SPARCserver 600MP's
  `dma` and `lebuffer` nodes (0028). It needs no downloads and
  fails with QEMU's image: `make check-functional-sparc`.
- `tests/functional/sparc64/test_openbios.py` does the same on sun4u: the
  virtual memory list (0003), the CPU's cache properties (0004), the active
  package (0005), `forth` (0006), `instance` in FCode (0007), the names of
  the PCI, ebus and IDE nodes (0009, 0011), `my-unit` (0010), a start with
  8 GB and `translate` there (0013, 0015), the 64-bit FCode tokens (0017),
  no floppy node (0025), the 8042's interrupts and its `kdmouse` child
  (0035, 0042), `aligned-allocator` (0037), the root node's name (0039)
  and released memory that comes back zero (0044).
  It fails with QEMU's image too: `make check-functional-sparc64`.
- `prom-env-test` and `boot-serial-test` (`make check-qtest-sparc` and
  `check-qtest-sparc64`) start OpenBIOS on every sun4m machine and on sun4u.
- `prom-env/mac99-pmu-adb` in `prom-env-test` (`make check-qtest-ppc`)
  runs nvramrc on `-M mac99,via=pmu-adb`, after the ADB probe through the
  PMU (0053). QEMU's image never gets there.
- No test here runs 0008, 0019 to 0023, 0026 or 0040 on sun4m, or 0014,
  0016, 0024, 0030 to 0033, 0036, 0038 or 0041 on sun4u: they need Solaris,
  SunOS, illumos, FreeBSD or NetBSD as the guest.

To try another image, give it with `-bios`.
