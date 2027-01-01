# SunOS 4.1.4 and Solaris 2.1 to 9 on the SPARCstation 5 and 20 (sun4m)

**TL;DR** `sunos414/run.sh` boots SunOS 4.1.4 on `-M SS-5` with LEMU's
OpenBIOS. An idle guest uses 2 to 4% of a host core, the screen can be any
size, and the keyboard and mouse behave like the real ones. `sol21/run.sh`
to `sol9/run.sh` boot Solaris 2.1 to 9 on `-M SS-20` with Sun's OpenBoot
2.25: 2.4 and later with the CG14 at 1280x1024, 2.1 to 2.3 with a cg3 at
1024x768.

## Kit

[sunos414/run.sh](sunos414/run.sh) and [run.cmd](sunos414/run.cmd) start the
kit `sunos414-lemu` (see [README.txt](sunos414/README.txt));
[release/mkrelease.sh](release/mkrelease.sh) packs it from the one build of
[../release](../release/README.md). They use LEMU's OpenBIOS and the disk
`sunos414.qcow2` at SCSI target 0.

[sol7](sol7/README.txt), [sol8](sol8/README.txt) and [sol9](sol9/README.txt)
are the kits `sol7-ss20-lemu`, `sol8-ss20-lemu` and `sol9-ss20-lemu`: Solaris
with its patch cluster, GNU tools and applications on `-M SS-20 -bios
ss20-obp-2.25.bin -m 512 -vga cg14`, the disk at SCSI target 3 and the
firmware's settings in `nvram.bin`. The same mkrelease.sh packs them.

[sol26](sol26/README.txt), [sol251](sol251/README.txt),
[sol25](sol25/README.txt) and [sol24](sol24/README.txt) are the kits
`sol26-ss20-lemu` to `sol24-ss20-lemu`, set up the same way with CDE.
[sol23](sol23/README.txt), [sol22](sol22/README.txt) and
[sol21](sol21/README.txt) are `sol23-ss20-lemu` to `sol21-ss20-lemu`, with
OpenWindows on `-vga cg3` (1024x768, the cg3's FCode in
`QEMU,cgthree.bin`). These three can't count past 1999, so their run.sh sets
the clock 28 years back (56 from 2028), which keeps the weekday and the leap
years. Their free software of 1996 was built for 2.4 and 2.5: small
libraries (`compat24.so`, `compat23.so`, `compat21.so`) add what their libc
lacks.

## Options

| Option | What it does |
|---|---|
| `-M SS-5,sunos-idle=off` | Let the idle loop spin, as SunOS does on a real machine (default: on) |
| `-M SS-20,solaris-idle=off` | The same for Solaris 2.1 to 9 with one CPU (default: on) |
| `-M SS-20,solaris-smp-idle=off` | The same for Solaris 2.5.1 to 9 with more than one CPU (default: on) |
| `-M SS-20,host-gl=on` | Solaris programs draw with the host's OpenGL (default: off). Needs the library in [hostgl](hostgl/README.md) |
| `-vga cg3 -g 1920x1080x8` | Screen size: 640x480 or more, a width that 8 divides. See [cgthree](cgthree/README.md) |
| `-m 256` | RAM. SunOS gets 16 MB less than this |

## RAM: give it 16 MB more than SunOS should have

- OpenBIOS keeps the top 16 MB of RAM for itself. `-m 32` leaves SunOS 16 MB
  (`mem = 16252K` at boot), `-m 256` leaves it 240 MB.
- With 16 MB, starting OpenWindows can panic the kernel
  (`BAD TRAP ... Data access exception` in `vuid_set_value`): at the first
  event of a kind the window system asks for 76 bytes without waiting, and
  it does not check that it got them. It is rare: once in 14 starts here.
- The SPARCstation 5 takes 256 MB at most.

## Idle

- SunOS 4 never halts the CPU: it spins in `idlework()`. LEMU finds that
  loop in the kernel and halts the CPU there until the next interrupt
  (`target/sparc/sunos_idle.c`).
- An idle guest uses about 2% of a host core at the text console and 4% with
  OpenWindows, where it used 100%. The clock, disk and network are as fast as
  before.
- It knows the loop of the 4.1.4 kernel. `-trace sparc_sunos_idle_match`
  prints a line when it finds it. It is off with more than one CPU.

## Solaris 2.x

LEMU's sun4m also runs Solaris 2.1 to 9 better than QEMU does:

- **Idle, one CPU.** Solaris calls the CPU module's `idle_cpu` hook in its
  idle loop. Only the microSPARC-II with the `pmc` driver stops the CPU
  there; the SS-10 and SS-20 always spin. LEMU finds the call and halts the
  CPU until the next interrupt (`target/sparc/solaris_idle.c`,
  `-trace sparc_solaris_idle_match`). Off with more than one CPU.
- **Idle, Solaris 2.1 and 2.2.** They have no `idle_cpu`: the idle thread
  spins on the dispatcher's state (`dqactmap` in 2.1, `disp_nrunnable` while
  `ncpus` is 1 in 2.2). LEMU finds the annulled branch back to the top of
  that loop and halts there when it has nothing to do
  (`-trace sparc_solaris_early_idle_match`). Idle: 2% of a host core, not
  100%.
- **Idle, more CPUs.** That loop never calls `idle_cpu`, and nothing tells
  an idle CPU that another queued work for it. LEMU halts it at the call of
  `disp_getwork` and wakes it when another CPU lowers its interrupt level
  with work queued, at an interrupt, or after 10 ms
  (`-trace sparc_solaris_idle_mp_match`).
- **More CPUs with Sun's PROM (SS-20, SS-10).** With `-smp 4` Sun's PROM
  started and listed one CPU, as LEMU let the others run only when OpenBIOS
  woke them. Now all start at reset, each reads its own module ID and has its
  own MXCC registers, and the IOMMU's arbiter register stops and starts the
  others. The PROM counts on a slow first CPU and on 1 ms being long, at
  reset and when Solaris has it start a CPU. So LEMU holds the calling CPU
  back until the other has had time on the host, and keeps its interrupts
  pending meanwhile. Solaris 9 shows four CPUs in `psrinfo` and idles at a
  few % of a host core. Not tried with an SS-10 PROM.
- **More CPUs hung.** A write to `%psr` in a delay slot, as in Solaris's
  `splx`, did not end the translation block, so an interrupt it let in
  waited. Two CPUs running Solaris stopped within minutes (QEMU 8.2 and
  later).
- **Power management (APC).** The registers are 16 bytes, as the firmware
  says, not 1. Solaris 2.6's `pmc` writes several at attach and panicked
  with `kernel write fault at addr=0x6a000002`. Register 0 still halts the
  CPU; the others keep what is written.
- **No-fault mode.** Solaris's window trap handlers on the SS-5 set and
  clear the MMU's no-fault bit twice per trap, and QEMU flushed the whole
  TLB each time: deep calls ran 4 to 10 times slower than on the SS-20.
  LEMU flushes only when the TLB holds an entry made in no-fault mode
  (`-trace sparc_mmu_ctrl_flush`).
- **CD after a SCSI bus reset.** The ESP refused Select with ATN after a
  bus reset, and Solaris 2.5.1 looped on `gross error in esp status` at
  its CD (QEMU 10.1 and later).

The qtests `sun4m-solaris-idle-test`, `sun4m-solaris-smp-idle-test`,
`sun4m-pil-delay-slot-test`, `sun4m-apc-test`, `sun4m-mmu-nofault-test` and
`sun4m-smp-prom-test` check these, and `am53c974-test` (i386) the ESP.

## OpenBIOS

`pc-bios/openbios-sparc32` is built with LEMU's patches
([../openbios](../openbios/README.md) has the list and the build script).
What changes for a guest:

- **Default boot.** OpenBIOS listed every empty SCSI target as a device, and
  the default boot (`disk:a disk`) failed when the disk was on target 3,
  where the SS-5 has it. Now only the devices that are there are listed,
  and `disk` is the disk.
- **Stop-A.** Stop-A (L1-A) on a running Solaris or SunOS, or a break on
  Solaris's serial console, turned the machine off. It now stops at the
  `ok` prompt, `go` resumes the guest and `boot` resets the machine first.
- **Solaris 2.3 and 2.4** get past their boot block and the kernel's first
  firmware calls.
- **Console bell.** The first BEL on a frame buffer console of Solaris or
  SunOS left the screen inverted and the console hung.
- **Sound.** The SS-5's CS4231 is at SBus level 5, processor level 9, as on
  the real machine, and the firmware's `intr` says so (`0x39`). Before,
  Solaris waited at a level the codec did not raise.
- **LX, Voyager, SPARCClassic and SPARCbook** no longer get the nodes of a
  codec or a power controller they don't have: Linux and NetBSD crashed on
  them.

`tests/functional/sparc/test_openbios.py` checks the device tree at the
firmware's prompt.

## NeXTSTEP 3.3 and OPENSTEP 4.2

NeXTSTEP and OPENSTEP for SPARC need one more option, or they hang, often
while they install:

```
-global sysbus-esp.irq-latency-us=250
```

Their SCSI driver starts a command while it holds a lock that its interrupt
handler takes too. A real disk takes a while to answer; LEMU's answers at once.
The option makes each interrupt of the SCSI chip come that many microseconds
later.

[os42/run.sh](os42/run.sh) and [ns33/run.sh](ns33/run.sh) start both systems
on the SS-20 with it. Their README.txt files say how to install from your own
CD. Their `nvram.bin` has the PROM's defaults with `diag-switch?` off: with an
empty one the PROM starts from the network.

- **It is off (0) by default.** Solaris, SunOS, Linux and the BSDs don't need
  it, and it slows the disk: these systems take four interrupts for a read.
- **250 is the recommended value.** OPENSTEP 4.2 on an SS-20 makes about 750
  reads of 8 KB a second with it. With 125 or less it can still hang when the
  host is busy. If it hangs with 250, try 500 (about 415 reads a second).

## Sun boot ROMs: the SS-10/SS-20 and what runs on them

`-bios ss20-obp-2.25.bin` starts Sun's own boot ROM of the SS-10 and SS-20,
OpenBoot 2.25 with its POST, instead of OpenBIOS; it is in `pc-bios`. Other
Sun ROMs (`-bios ss5.bin` and so on) are not part of LEMU. With
one, NetBSD 10.1, OpenBSD 5.9, OPENSTEP 4.2 for SPARC and Solaris 2.6 to 9
(the installers too) run on the SS-5 and the SS-20, and NetBSD and OpenBSD
run X11 on the SS-20. LEMU added what they need:

| Option | What it is |
|---|---|
| `-vga cg14` | SS-10/20: the cgfourteen frame buffer on a VSIMM, with its SX engine (`hw/display/cg14.c`, `sun-sx.c`). 24 bit colour, hardware cursor, vertical retrace interrupt. **Needs a Sun ROM**: OpenBIOS has no FCode for it. |
| `-global sun-cg14.vram-size=4194304` | 4 MB of video RAM instead of 8 MB: the resolution follows the RAM, as on real boards (1152x900 instead of 1280x1024). `-g` picks 1024x768, 1152x900, 1280x1024, 1600x1280 or 1920x1080 |
| `-vga cg6` | A cgsix (TGX+) with its own FCode, so OpenBIOS draws on it too: 8 bit colour, hardware cursor, the FBC blitter (`hw/display/cg6.c`). Sizes 1024x768, 1152x900 (default), 1280x1024, 1600x1200. NetBSD uses it with Xorg's `suncg6` driver; SunOS 4's and Solaris' X servers have what they draw with |
| `-nic model=sun-hme-sbus` | An SBus Happy Meal Ethernet in slot 1 (`hme` is short for it), with the bit-banged MII that Solaris' `hme` driver uses. NetBSD and Solaris 2.6 bring it up. `-device sun-hme-sbus,slot=N` adds more |
| Other SBus cards | `-device sun-qfe-sbus`, `sun-le-sbus`, `sun-qe-sbus`, `sun-gem-sbus`, `sun-isp-sbus`, `sun-swift-sbus` or `sun-sunpc-sbus`, each with `slot=N` (1 without it): see "SBus cards" in `machines/ultra2/README.md`. Tried on the SS-20 with Sun's PROM and the Solaris 7 CD: `qfe`, `hme` and `le`, a ping through each port |
| USB | `-device sun-ehci-sbus,id=usb` (USB 2.0) or `sun-ohci-sbus` (1.1): a mouse with a wheel and disks in Solaris 8 and 9, see "USB" in `machines/ultra2/README.md` |
| SS-20 audio | The DBRI and its CS4215 codec (`hw/audio/sun-dbri.c`). NetBSD and OPENSTEP play through it |
| SS-5 parallel port | A register-only SBus `bpp`, so the ROM finds it (`hw/char/sun-bpp.c`) |
| `-vga tcx -g 1152x900x24` | The TCX at 1152x900, and 24 bit colour that works under the Sun ROM |

Smaller things the ROMs and the guests needed:

- **Solaris on the SS-20.** The MXCC register reads and window, and the
  stream errors that tell the ROM a memory bank is missing, reach the error
  register instead of trapping. Solaris spun at startup without them.
- **SCSI.** `MODE SENSE` page 0 answers with an empty page, as OPENSTEP's
  `sd` driver wants (`quirk_mode_page_vendor_specific_empty` of `scsi-hd`; on
  for the sun4m machines, off elsewhere).
- **CD-ROM for Solaris 2.1 to 2.5.** Their `sd` driver reads the CD's
  block size from the block descriptor of MODE SENSE, which MMC drives leave
  out; 2.1 to 2.3 send MODE SELECT without the PF bit; all of them set the
  error recovery page. QEMU refused each, and the installer panicked with
  `Cannot mount root on .../sd@6,0`. The sun4m machines turn on the `scsi-cd`
  quirks `quirk_mode_sense_rom_use_dbd`, `quirk_mode_page_vendor_specific_apple`
  (it lets PF=0 through) and `quirk_mode_select_ignore`. Solaris 2.0 runs
  only on the sun4c, which QEMU does not have.
- **Ethernet.** The SBus Lance does not pad internal loopback frames, and a
  DMA bus error stops the chip (`lance_compat` in `hw/net/lance.c`; the PCI
  chip is as before).
- **IOMMU.** Only a faulting write interrupts the CPU. A guest that leaves a
  DMA master running across an IOMMU rebuild (OPENSTEP's Lance after an
  aborted network boot) took the interrupt for a read at a point where it
  could not handle it. `-global sun4m-iommu.read-fault-irq=on` brings the old
  behaviour back.
- **Serial.** The chip drops a pending transmit interrupt when the driver
  turns transmit interrupts off (OpenBSD's `zs` relies on it;
  `txint-follows-ie` of `escc`, on for the sun4m machines). The keyboard
  answers a command 10 ms later, as a real one does: NetBSD only starts
  waiting for the answer once the command has gone out
  (`-global escc.chnA-sunkbd-reply-delay-ns=0` answers at once, which is what
  other machines do).
- **SX raster operations.** Xsun encodes a ROP count of 32 like 16. After a
  load of 32 registers one such ROP means all 32 (the XOR outline of a
  window move), but a PutImage with `GXxor` sends two of 16. LEMU does 16 and
  keeps the rest until it sees whether the second half follows
  (`tests/qtest/sun4m-sx-test.c`). Without that, pictures with transparent
  parts came out in stripes of 16 pixels.
- **The 1600x1280 mode** on the cg14 runs at 76 Hz; Solaris 2.6's driver
  expects 66 Hz, so the installer needs `setenv output-device
  screen:r1600x1280x66` at the `ok` prompt (see the note in `hw/display/cg14.c`).

Not in LEMU: the CS4231's capture (its registers keep what is written and the
pipe reads as empty). The SS-20 POST reports an I_TLB mismatch
(`Case 0000000f`) and goes on.

## Keyboard and mouse

Both are on one serial chip (`hw/char/escc.c`): the keyboard on channel A,
the mouse on channel B. What LEMU fixed:

- **Freeze and jumping pointer.** When a keyboard byte and a mouse byte
  waited together, the chip named the wrong one. SunOS then threw a mouse
  byte away (the pointer jumped) or took the interrupt for ever (the guest
  hung until the next key, for example while Shift was held and the mouse
  moved).
- **Caps Lock and Num Lock.** Every second press was lost.
- **Key repeat.** The host's key repeat was passed on, on top of SunOS's
  own, so a key held a little too long typed twice.
- **Mouse packets.** A full queue cut a packet in half.

`tests/qtest/sun4m-escc-test.c` checks all of these.

What SunOS does by itself, which a script that moves the mouse must know:

- **The first 48 mouse packets do nothing.** When the window system opens
  the mouse, the kernel tries line speeds, and at each one it throws the
  first packets away: 48 at 9600 baud, where it starts (`msopen`, `msrserv`
  and `msrput` in the kernel). The emulated mouse has no line speed, so
  SunOS stays at 9600. The pointer follows from packet 49 on. A hand on the
  mouse loses a moment once; a script has to send 48 moves first.
- **The pointer speeds up.** OpenWindows doubles some moves (`xset q`:
  acceleration 2/1, threshold 15), so moves out and back may not end where
  they began. `xset m 1 1` turns it off, and then they do.

**A wheel.** No Sun mouse has one, and the mouse's protocol has no place for
it. `-global escc.sunmouse-wheel=on` sends it in a way made up for LEMU: one
byte between two packets, `0x90` plus the steps as a signed number of four
bits, down positive. The guest needs a driver for it; there is
[one](https://github.com/jadenekotenshi/WheelMouse) for NeXTSTEP 3.3 and
OPENSTEP 4.2. It is off by default.

The emulated keyboard is a Type 5 with the US layout. Stop (L1) and the
other keys on its left side have no key on a PC or Mac keyboard.

## Screen

- `-vga cg3` is the frame buffer for SunOS 4: 8 bits, any size. OpenWindows
  and SunView use the whole screen.
- The text console is drawn by OpenBIOS in the top part of a big screen (the
  top 409 lines at 1920x1080). SunOS wants 34 rows; it gets 51 there.
- SunOS 4.1.4 boots with up to about 6 MB of pixels: 3200x1800 works,
  3200x2000 resets at boot.

## CD-ROM

- SunOS 4 reads a CD in blocks of 512 bytes and looks for the drive at SCSI
  target 6 (`sr0`). QEMU's CD drive has blocks of 2048 bytes by default, and
  SunOS then fails with `I/O error`.
- This works, as in `sunos414/run.sh`:
  `-drive file=cd.iso,if=none,id=cd,media=cdrom,readonly=on,format=raw
  -device scsi-cd,drive=cd,scsi-id=6,physical_block_size=512`,
  then `mount -rt hsfs /dev/sr0 /cdrom` in SunOS.
- SunOS says `sr0: Unrecongized Vendor 'QEMU'` at boot and uses the drive.

## Old programs and the FPU state

- Some old static SunOS programs save the FPU state in their signal handler
  with `st %fsr` and `ld %fsr` words that have rd 4 (c92ba0e0, c90ba0e0, from
  an old libc's `_sigtramp`). Real V7 and V8 chips ignore rd there.
- QEMU 8.2 and later raised an illegal instruction for them, so these
  programs died with SIGILL at their first signal. One is `islandLIC`, the
  licence daemon of Island Productivity Series 3.0 (1992). LEMU takes any rd
  on sparc32 (`fsr_rd_ok` in `target/sparc/translate.c`).

## SPARCserver 600MP

`-M SS-600MP` runs SunOS 4.1.2 and Solaris 2.5.1, with LEMU's OpenBIOS or
with Sun's own boot PROM (ROM Rev. 2.14, given with `-bios`). The Solaris
2.1 to 2.5 CDs boot to their installer under the PROM. Solaris 2.6 and
later refuse the machine by its name, as on the real one.

```sh
qemu-system-sparc -M SS-600MP -m 256 -bios ss600mp.bin -nographic \
    -drive file=disk.qcow2,if=scsi,unit=3,format=qcow2 -nic user,model=lance
```

- The PROM passes its power-on self test and stops at `ok` after about ten
  seconds; type `boot disk` or `boot cdrom`. A blank NVRAM gets the PROM's
  configuration area with `auto-boot?` and `diag-switch?` false and
  `skip-vme-loopback?` true. `-prom-env` has no effect with the PROM.
- Without `-bios`, OpenBIOS boots the disk on target 3 by itself. It names
  the SCSI's DMA node `dma` and puts the lance under `lebuffer`, which is
  where SunOS 4.1.2 looks for them.
- The lance works in a buffer memory of its own (128 KB), not through a DMA
  engine, and the SCSI's DMA is the ESC gate array, as on the real machine.
- One CPU with the PROM: with more it does not reach `ok`. Under OpenBIOS
  Solaris 2.5.1 boots with `-smp 2` and lists both CPUs; SunOS 4.1.2 stops
  there with a fatal trap, so give it one.
- There is no VMEbus: the interface's registers answer, with nothing behind
  them, and the I/O cache only stores what is written to it. The audio chip
  is registers that read 0, enough for SunOS's driver to attach; no sound.
- A frame buffer added after the install (`-vga cg3`) needs one reconfigure
  boot under Solaris (`boot disk -r`) before `/dev/fb` is there.

## Testing a change

Work on a copy of the disk, with user networking, never bridged:

```sh
cp -c sunos414.qcow2 /tmp/test.qcow2
qemu-system-sparc -name test -M SS-5 -m 256 -vga cg3 -display none -monitor none \
    -drive file=/tmp/test.qcow2,if=scsi,bus=0,unit=0,format=qcow2 \
    -nic user,model=lance,net=192.168.1.0/24,host=192.168.1.10,hostfwd=tcp:127.0.0.1:41423-192.168.1.123:23
```

- The guest keeps its fixed address, so the user network is given the
  guest's subnet (`net=`) and the forward names the guest's address.
- Log in with the MCP tools: `serial-connect` to port 41423, user `root`, no
  password, shell `csh`.
- `vm-stats` shows whether the CPU halts when idle; `debug-profile` shows
  where it spins.
- Kernel symbols: `nm -n /vmunix` in the guest, then `debug-symbols`.
