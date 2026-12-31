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
- More PGX64s: `-device ati-rage-pro,vram-mb=8,addr=4`, and `addr=5`.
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

## State

Work in progress. On an Apple M-series Mac:

- OpenBoot starts with one to four CPUs and up to 4 GB, on the Creator, a PGX64
  or ttya, and finds the disks, the CD and the network.
- The Solaris 10 1/13 DVD boots to its shell with four CPUs, and `prtdiag` lists
  them all. Its installer runs; an installed disk has not been started yet.
- Not tried: X, the network under load, other systems.
- No sound, and no floppy or parallel transfers: the EBus' DMA has no data path.
- OpenBoot measures the CPU's speed between two timer interrupts. On a busy
  host these are late and it gets up to 576 MHz instead of about 452. Solaris
  times by that value.
