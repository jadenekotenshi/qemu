# Power MachTen 4.1.4 on the Power Mac G4 (mac99)

**TL;DR** `machten414/run.sh` boots Mac OS 9.2.2 on
`-M mac99,via=cuda,abs-mouse=on` with OpenBIOS, and Mac OS starts Tenon's
Power MachTen 4.1.4 (4.4BSD on Mach, as a Mac program). The machine is
QEMU's own; LEMU adds an IDE fix, the seamless mouse, a screen that takes
the window's size ([qemuvga](qemuvga/README.md)) and the kit.

## Kit

[machten414/run.sh](machten414/run.sh) and [run.cmd](machten414/run.cmd)
start the kit `machten414mac99-lemu` (see
[README.txt](machten414/README.txt));
[release/mkrelease.sh](release/mkrelease.sh) packs it from the one build
of [../release](../release/README.md):

    sh release/mkrelease.sh machten414 VMDIR STAGE/ppc machten414mac99-lemu.tar.lz

`VMDIR` holds the disk `disk.qcow2`. The kit gets it as
`machten414.qcow2`, with `openbios-ppc`, `vgabios-stdvga.bin` and `qemu_vga.ndrv` in its
`share` folders.

## Machine

| Option | Why |
|---|---|
| `-M mac99,via=cuda` | ADB keyboard and mouse on CUDA. Mac OS 9 shuts the machine down through it: `halt` in MachTen ends QEMU. The PMU's ADB (`via=pmu-adb`) works too since LEMU's PMU answers ADB commands as a real one does ([../openbios](../openbios/README.md), patch 0053); before, Mac OS 9.2.2 had no mouse and said "Apple Monitor Plugins did not load completely". |
| `abs-mouse=on` | Seamless mouse: LEMU puts the host pointer's position in Mac OS's low memory, as on the q800 (`hw/input/adb-mouse.c`), read through the page table as the supervisor. `abs-mouse=off`: the relative ADB mouse. |
| `-m 512` | Mac OS 9 and MachTen use less, but more does no harm. |
| `-g 1024x768x32` | The start mode: OpenBIOS sets it, the qemu_vga.ndrv driver gives it to Mac OS. |
| `-device VGA,resize=on` | The screen takes the host window's size, with LEMU Resize in the Extensions folder: see [qemuvga](qemuvga/README.md). |
| `-nic ...,model=sungem` | Open Transport has a driver for the Sun GEM. |
| `if=ide,index=0` | The disk on the first IDE channel. `index=2` is the CD. |

- Mac OS "Restart" works since LEMU clears the BATs and segment registers
  in the CPU reset (`target/ppc/cpu_init.c`). Before, OpenBIOS ran through
  the BATs Mac OS left, wrote its data to the ROM and hung.
- Drive Setup 2.x of Mac OS 9.1 and up sends ATA SET FEATURES 0x88 (and
  other ATA-1 and ATA-2 subcommands) before it initializes a disk. LEMU
  accepts them (`hw/ide/core.c`); upstream QEMU aborts the command and
  Drive Setup says the disk can not be initialized.

## Network

- Mac OS gets its address by DHCP (Open Transport, TCP/IP control
  panel). Power MachTen uses Open Transport for TCP/IP, so `netstat`
  shows no inet sockets.
- The kit gives slirp `net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1`:
  Mac OS gets 192.168.1.15, and MachTen Controls has 192.168.1.1 as its
  name server. Without one MachTen uses 127.0.0.1, and telnetd and ftpd
  then wait about a minute on each reverse lookup.
- MachTen's licence is tied to the network card's address. The kit sets
  no `mac=`, so the guest has QEMU's default 52:54:00:12:34:56, and the
  kit's disk has the licence number entered for it. With another
  address MachTen asks for the number again at start.
- telnet: MachTen's telnetd prints its banner, then waits for a key
  before the login prompt.

## Making a kit

1. Copy the VM's disk (`cp -c`) and boot the copy with the kit's slirp
   line and `restrict=on`, never on the LAN.
   To copy files in from a LAN host (NFS), boot it once on QEMU's default
   slirp network (`-nic user,model=sungem`): Mac OS takes 10.0.2.15 by
   DHCP, and gets the kit's address again at the next start.
2. Answer MachTen's licence question (the new address), then telnet in
   as root. Clear root's shell history, `/var/log/*`, `wtmp`,
   `lastlog` and `/tmp`. Keep only `localhost` and the guest's own name
   in `/etc/hosts`. In MachTen Controls > Networking, set the domain to `local`
   (the LAN's goes into `/etc/hosts`), then
   `/bin/sh /etc/rc.config /dev/preferences && cp /dev/preferences /etc/Install.conf`
   (as `/etc/rc` does at boot) and remove the `/etc/PRE.*` folders it
   leaves: they hold the old files.
3. Fill the free space with zeros from MachTen, which has no `/dev/zero`:
   a perl loop of `syswrite` with 64 KB of zeros, then 1 KB files for the
   last fragments, on `/tmp` (the root FFS file), `/usr/X11R6` (the X11
   FFS file) and `//` (the HFS volume, in files of less than 2 GB), then
   remove the files. The HFS part runs at about 0.4 MB/s: for 4.1.4 it was
   stopped after 1.1 GB.
4. `halt`. The fill can't reach the FFS reserve (minfree, 10%, even for
   root) and the free fragments of partly used blocks, which still held
   old shell commands and LAN names. Zero them offline on a raw copy:
   `qemu-img convert -O raw disk.qcow2 disk.raw`, then
   `python3 -I machines/q800/release/ffszero.py disk.raw START --write` for
   each FFS file, START = its first sector (the superblock magic `0x011954`
   is at 8192 + 1372 bytes into it). Scan the raw copy for the LAN's
   addresses and names, convert it back to qcow2, then pack.
5. Run `/sbin/fsck -n '//MachTen 4.1.4/MachTen_FFS' /MachTen_Folder/X11R6_FFS`
   on a test boot of the packed disk. In the 4.1.4 capture the block of the
   directory `/var/at/jobs` came out as zeros (cause unknown, the user's disk
   was fine), so the next unclean stop ended in "RUN fsck MANUALLY". The
   block was copied back from the user's disk.

## Known problems

- XMachTen gets no keys, and its pointer does not follow the seamless
  mouse: it decouples the Mac cursor (CrsrCouple 0) and reads motion
  itself. With `abs-mouse=off` the pointer moves; keys still don't reach
  the X clients. It was the same with `via=pmu` and USB (where the
  pointer moved 0.1 pixel a count). X gets no events at all: no keys,
  clicks or motion in xev. Mac OS posts the keys and an application takes
  them from the event queue at once, but they reach neither the X server
  nor the tty of its terminal window (`/dev/wina0`). Tenon's Mac OS 9.1
  update (new MachLib, SocketLib, OTSocketLib) is on the disk. A report
  from 2004 (comp.unix.machten) has the same on a real G4 with Mac OS 9,
  so it is MachTen's, not QEMU's; Tenon gave Mac OS 8.5 on a G3 as the
  best host.
- Once X has run, quitting MachTen (`halt`, or File > Quit) hangs the VM;
  `startX` from telnet hangs at once. `startX` from the console terminal
  window works, and so do X clients started from telnet. After X: `sync`,
  then `quit` in the monitor. Mac OS then runs Disk First Aid at the next
  start, and MachTen's fsck salvages the summary information.
