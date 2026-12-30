NetBSD/atari 6.1.4 on an Atari TT030, in LEMU (QEMU)
====================================================

An Atari TT030: 68030 with MMU, 68882 FPU, 10 MB ST-RAM, 64 MB TT-RAM,
TOS 3.06, the TT high resolution monitor (1280x960 mono) and a 1.9 GB
SCSI disk with NetBSD/atari 6.1.4 (ATARITT kernel). An EtherNEC
network card on the cartridge port connects it to the internet through
QEMU's user networking (NAT).

The disk is the one of ataritt-netbsd614-hatari.tar.lz. This kit runs it
in LEMU, a QEMU with an Atari TT machine (-M ataritt), not in Hatari.

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with
glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
You need nothing else. ./run-crazydots.sh (run-crazydots.cmd) adds a
Crazy Dots II colour card: see "Crazy Dots II" below.


Start
-----

- The login prompt comes after about 30 seconds. Log in as root, no
  password. Set one with passwd.
- The console is 160x60 characters. MONITOR=color ./run.sh (Windows: set
  MONITOR=color, then run.cmd) gives a colour monitor and an 80x25
  console (640x400), without X11.
- In X, click in the window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G
  on a Mac) lets it go.
- The terminal is the TT's serial port (Modem 1, NetBSD's ttyB0), with a
  login: prompt. It also holds the QEMU monitor: Ctrl-A C switches
  between them.
- Stop NetBSD with   shutdown -h now   and wait for "halted", then close
  the window. QEMU does not exit by itself.
- After   reboot   TOS waits about 80 seconds for the disk, as a TT does
  after power-on. Then NetBSD starts.
- Extra QEMU options are passed through, e.g.
  ./run.sh -display vnc=127.0.0.1:1
- macOS: if the binary is blocked, run xattr -cr . in this folder.


Disk
----

netbsd614.qcow2 is a NetBSD-only disk (no GEMDOS partition), 1.9 GB:

  sd0a  1.7 GB  /  (FFS, with log)
  sd0b  137 MB  swap

The host name is foo.net.local (from the install this disk comes from).
The time zone is PST8PDT:
  ln -fs /usr/share/zoneinfo/Europe/Berlin /etc/localtime   changes it.


Network
-------

- ne0 (the EtherNEC) is 10.0.2.15, the gateway 10.0.2.2, DNS 10.0.2.3,
  set in /etc/rc.conf and /etc/resolv.conf. ftp, telnet, ping and
  ntpdate work.
- 10.0.2.2 also reaches your computer's own 127.0.0.1.
- run.sh forwards your computer's 127.0.0.1 port 2339 to telnet, and
  port 2539 to rsh:
    telnet 127.0.0.1 2339          log in as root, no password
    rsh -p 2539 -l root 127.0.0.1 uname -a   (root's .rhosts is "+ +")
  Set a root password before you open these ports to other computers.
  FWD=... ./run.sh sets other forwards, as QEMU hostfwd rules
  (tcp:127.0.0.1:2339-:23), comma separated. FWD= ./run.sh sets none.


X11
---

The disk has the XFree86 3.3.6 X server for the Atari from NetBSD 1.6.2
(XF68_FBDev) and its XF86Config for 1280x960 mono. Log in as root on the
console and type   startx   to get twm, an xclock and 3 xterms. Move the
mouse into a window to type in it. To stop X, type exit in the "login"
xterm, then   clear.


Crazy Dots II
-------------

./run-crazydots.sh (Windows: run-crazydots.cmd) adds a Crazy Dots II,
a Tseng ET4000 colour card on the VME bus, with 2 MB (the real card has
1 MB). Its screen is a second window. ./run.sh is the TT without it. Log in as root and type
startcd2   for X on it: 1600x1200 in 256 colours (XF68_SVGA with
/usr/X11R6/lib/X11/XF86Config.cd2). Ctrl-Alt-Keypad+ and - change the
mode: 1280x1024, 1024x768, 800x600, 640x480.

The NetBSD 6.1.4 kernel finds the card (et4k0), but it has no
/dev/etvme (its device table keeps the driver's old name, et), and it
lets X map only 1 MB. /netbsd has a 14-byte patch for both. /netbsd.orig
is the kernel without it.


Web browser
-----------

Archaic (https://github.com/tenox7/archaic) is in /usr/local/bin. It
shows the web pages that WRP renders on your computer:
1. On your computer, run WRP (https://github.com/tenox7/wrp): wrp
   It listens on port 8080. NetBSD reaches it at 10.0.2.2:8080.
2. In NetBSD, start X (startx), then type   archaic &   in an xterm.
Ctrl-Q quits. The source is in /usr/local/src/archaic.


Known problems
--------------

- No floppy drive and no sound yet.
- With MONITOR=color, the X server crashes at the start: use TT high, the
  default.


LEMU
----

The Atari TT machine in LEMU (-M ataritt) has ports of Hatari's device
logic: the MFPs, the keyboard processor (IKBD), TT video, the clock and
NVRAM, the NCR5380 SCSI and the network cards. Notes: machines/ataritt
in the QEMU source.

AI agents (macOS, Linux): in this folder,
  claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge
(on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or
bin/linux-aarch64) lets an agent such as Claude Code see the screen and
use the keyboard, mouse and serial ports of the running VM. See MCP.md
in the QEMU source.

QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see
bin/COPYING). qemu-system-m68k --version names the commit.
NetBSD is BSD licensed (https://www.netbsd.org/about/redistribution.html).
TOS belongs to its owners.
