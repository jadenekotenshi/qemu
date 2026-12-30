Atari System V 1.1-06 on an Atari TT030 with a Crazy Dots II, in LEMU
=====================================================================

An Atari TT030: 68030 with MMU, 68882 FPU, 10 MB ST-RAM, 256 MB TT-RAM,
TOS 3.06, a Crazy Dots II colour card (Tseng ET4000, 2 MB) with X at
1600x1200 in 256 colours, the TT high resolution monitor (1280x960
mono, the console) and a 1 GB SCSI disk with Atari System V (ASV, UNIX System V Release 4 for the
TT), production release 1.0 with Update 1.1-06 (1992). A Riebl network
card on the VME bus connects it to the internet through QEMU's user
networking (NAT).

The disk is the one of ataritt-asv1106-ultimate+sp1-hatari.tar.lz: the
ultimate disk plus parts of Slaapliedje's Atari System V Service Pack
1, such as the TT-RAM patch (256 MB). See "Service Pack 1" below. This
kit runs it in LEMU, a QEMU with an Atari TT machine (-M ataritt), not
in Hatari. The kit
ataritt-asv1106-ultimate-lemu.tar.lz is the same disk on the TT screen.

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with
glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
You need nothing else.


Start
-----

- QEMU opens two windows: the Crazy Dots II (1600x1200) and the TT
  screen (the console messages). The X login comes on the Crazy Dots
  window after about 20 seconds. Log in as root. Root has no password:
  at "Password:" push Return. Set one with passwd.
- If the boot stops at "Boot: hd(0,0)unix", push Return. A key or a
  mouse move in the window during the boot loader's countdown stops it
  there.
- run.sh and run.cmd start QEMU with -icount shift=auto: the TT's clock
  then counts instructions. Without it, a busy host could stop the boot
  at "Boot:" or hang it after "Loading unix".
- Click in the window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a
  Mac) lets it go. In X, click in a window before you type in it.
- The left mouse button on the desktop opens the menu. New Window
  starts an xterm.
- The terminal is the TT's serial port (Modem 1): the boot loader, then
  a login: prompt. It also holds the QEMU monitor: Ctrl-A C switches
  between them.
- Stop ASV as root with   init 0   and wait for "System secured for
  powering down", then close the window. QEMU does not exit by itself.
- Extra QEMU options are passed through, e.g.
  ./run.sh -display vnc=127.0.0.1:1
- macOS: if the binary is blocked, run xattr -cr . in this folder.


Disk
----

asv.qcow2 is a clean install, made from scratch from Atari's media: the
boot floppy, the supplemental floppy and the Runtime tape (repaired:
the only dump of it had 3 gaps). Then the network was set up, all
packages of the Atari Devel tape were installed, and then newer GNU
tools and programs (in /usr/local).

- Runtime: the OS, X11R4, Motif 1.1.3, ASVTools, kermit, less, mush,
  sc, mtools, patch, shar.
- Devel tape: CDS cc, gdb 3.5, perl 4, rcs, gnudiff, indent, gdbm,
  X11 and Motif headers and libraries, gcc 1.39 and g++ 1.37 (now
  gcc139 and g++137), bison 1.18 (now bison118).
- GNU: gcc and g++ 3.3.6 (also /usr/bin/cc), GNU make 3.76.1 (gmake),
  m4 1.4.1, autoconf 2.50, bison 1.27, grep 2.2, gzip 1.2.4, termcap
  1.3.1, termutils 2.0.
- Programs: bash 2.05b, ncftp 3.2.6, NEdit 5.1.1, Archaic 0.14, NCSA
  Mosaic 2.7 (also Mosaic-2.5 and xmosaic 1.2), joe 2.9, pico 4.9,
  MicroEMACS 3.12 (me), xcoral 3.2, tgif 2.16, X11-Basic 1.00 (xbasic),
  top, deco, libjpeg, libpng, zlib.
- The Apps submenu of the desktop menu starts the web browsers, the
  editors, tools (tgif, X11-Basic and its editor) and toys.
- X11-Basic is a BASIC like GFA-BASIC on the Atari ST, with graphics in
  an X window. Its examples are in /usr/local/lib/xbasic/examples.
  Apps > Tools > X11-Basic Editor (xbedit) is NEdit with BASIC
  highlighting: F5 saves the program and runs it in an xterm.
- In me, Ctrl-S (save) stops the terminal output: run stty -ixon
  first, or save with Esc Z. Apps > Text Editors > MicroEMACS does it.
- Archaic (github.com/tenox7/archaic) shows today's web sites, with
  HTTPS: it is a client of WRP, the Web Rendering Proxy
  (github.com/tenox7/wrp), which runs on your computer and renders each
  page as a picture. Start WRP on port 8080, for example:
    docker run -d -p 127.0.0.1:8080:8080 tenox7/wrp
  then in an xterm on the TT:  archaic &
  It finds WRP at 10.0.2.2:8080. Ctrl-Q quits.
- Atari's GEM porting kit (XFaceMaker 2, AtariLib, Motif) and two GEM
  programs ported with it. Apps > Tools > XFaceMaker 2 starts the
  interface builder (or type xfm). The programs:
  - addr, a GEM address book: Atari's sample from the 1991 developer
    release. Apps > Tools > Addr, or type addr. Its database files go
    in the current folder. The source is in /usr/local/src/samples/
    gem.examples (README.ultimate lists our fixes), with UniSoft's
    SCSI driver example in scsi_sample.
  - Landmine, Atari's 1992 GEM mine game by Kenneth Soohoo, ported in
    2026. Apps > Toys > Landmine, or type landmine. The port, the GEM
    source and a GEM .RSC to FaceMaker converter are in
    /usr/local/src/landmine.
- Apps > Motif Demos starts the Motif 1.1.3 demos, built from their
  source in /usr/lib/X11/xmdemos.
- From the 1991 developer release: XConsole (System Administration
  Tools > Console Config (1991)), startx, makedepend, showrgb, xdpr,
  crypt (DES), setfont, the code set maps in /usr/lib/codeset, spr and
  spradm (Atari's System Problem Report forms), and sample twm and xdm
  setups (/usr/lib/X11/twm, /usr/lib/X11/xdm.net and xdm.nonet,
  /home/X-distr).

It is asv-ultimate+sp1.img.lz from os/asv/diskimages on osarchive,
booted once with a Riebl card (that image has a kernel made for a
NetUSBee; with a Riebl the first boot rebuilds it). Without Service
Pack 1, it is asv-ultimate.img.lz. That
folder also has the disks of the earlier steps (Runtime only; with
networking; with the Devel tape, as Atari shipped it), and the repaired
Runtime tape is in os/asv/installmedia. The packages built for ASV are
in os/asv/gnu.


Network
-------

- The host name is ultiasv. The interface is en0 (driver la). DHCP
  (dhcpc) gives it 10.0.2.15/24, the gateway 10.0.2.2 and DNS 10.0.2.3
  (/etc/resolv.conf). Host names come from /etc/inet/hosts first, then
  from DNS.
- 10.0.2.2 also reaches your computer's own 127.0.0.1.
- run.sh forwards your computer's 127.0.0.1 port 2336 to telnet, and
  port 2536 to rsh (the TT-screen kit has 2337 and 2537, so both can
  run at once):
    telnet 127.0.0.1 2336          log in as root, no password
    rsh -p 2536 -l root 127.0.0.1 uname -a   (root's .rhosts is "+ +")
  Set a root password before you open these ports to other computers.
  FWD=... ./run.sh sets other forwards, as QEMU hostfwd rules
  (tcp:127.0.0.1:2336-:23), comma separated. FWD= ./run.sh sets none.
- inetd also runs rlogin, rcp and ftp. ftp as root needs a password
  first.


Known problems
--------------

- nslookup fails ("Not implemented"): it uses inverse DNS queries, and
  today's DNS servers do not answer them. Other look-ups work (ping,
  telnet, ftp).
- An X program started from telnet or rsh waits while the X login
  screen shows. Log in on the X screen first. Then give it
  DISPLAY=localhost:0 (not :0, see "Crazy Dots II").
- g++ -O2 can stop with "virtual memory exhausted": ASV allows 16 MB
  for each process, also with 256 MB of memory. As root, run first:
  ulimit -d 49152; ulimit -v 49152
- Most web sites today use https, which Mosaic cannot open: use http
  sites, or Archaic. Mosaic shows GIF pictures; JPEG and PNG pictures
  show as an icon (Mosaic-pngjpeg can show them, but it crashes on
  them). Mosaic-2.5 and xmosaic need IP addresses, not host names.
- X11-Basic 1.00 shows each program line while it runs: put ECHO OFF
  as the first line of a program, as the examples do.
- In /usr/lib/X11/xmdemos, motifanim and mre stop with UIL colour icon
  errors. The hebrew and kanji demos
  ask for font names that ASV's fonts do not have, so they show the
  default font. Apps > Motif Demos has the others.
- No floppy drive and no sound yet.


Crazy Dots II
-------------

The Crazy Dots II from TKR is a Tseng ET4000 colour card for the TT's
VME bus. Atari System V has no driver for it: this disk has a new X
server for it, Xcd2 (/usr/bin/X11/Xcd2), an X11R6.3 server made in 2026
from Slaapliedje's X11R6.3 port for ASV. It runs the card at 1600x1200
in 256 colours, with ASV's own X11R4 and Motif programs.

- xdm starts Xcd2 from /usr/lib/X11/xdm/Xservers. Change -mode there
  for another size: 640x480, 800x600, 1024x768, 1152x864, 1280x1024,
  1600x1200. Xcd2 -listmodes lists them.
- The X libraries of Xcd2 have only TCP, so the display is
  localhost:0. Programs started by hand (telnet, rsh) need
  DISPLAY=localhost:0 (or ultiasv:0). /etc/X0.hosts lets localhost and
  ultiasv in.
- mwm, xterm and the other X11R4 programs get colours from
  /usr/lib/X11/xdm/Xcd2colours (Xsession loads it). Xsetup makes the
  desktop blue.
- The card's 2 MB at VME 0xC00000 is where ASV looks for a Riebl card,
  so the Riebl row in /stand/edt_data moved to VME 0xE10000
  (edt_data.stock is the old file) and the kernel was relinked
  (/sbin/buildsys). run.sh sets riebl-addr=0xe10000. Without the card
  xdm has no X server: for the TT screen use the other kit.
- The source of Xcd2, how it was built and the details are in
  /usr/local/src/xcd2. The old xdm files are the *.stock files in
  /usr/lib/X11/xdm.
- LEMU gives the card 2 MB. The real card has 1 MB: then 1152x864 is
  the largest mode. Xcd2 has not run on a real card: on one, its clock
  select (-clock N) must be set by hand.


Service Pack 1
--------------

These parts come from Slaapliedje's Atari System V Service Pack 1
(unofficial), https://github.com/slaapliedje/atari-sysv-sp1 (GPL-2.0).
Thank you, Slaapliedje!

- TT-RAM up to 256 MB: the stock kernel hangs with more than about
  64 MB. The patch moves the kernel's per-page tables to TT-RAM and
  lets it use up to 256 MB.
- A swap file: ASV keeps swap for all program memory, so with more
  than 160 MB of memory it adds /home/swapfile (the size of the
  memory) at boot.
- DLM, the loadable kernel module loader by Ash Nazag (kdedon) for
  AMIX (MIT), ported to ASV by Slaapliedje: modadmin, mkksym.
- dhcpc, and sp1hw, which finds the network card at boot.
- Modules for a NetUSBee (nu, its chip code is Ash Nazag's, MIT), a
  DaynaPORT SCSI/Link (dp) and USB on the NetUSBee (ub, FreeMiNT's USB
  stack, GPL-2). LEMU has none of these cards: they are for Hatari
  (ataritt-asv1106-ultimate+sp1-hatari.tar.lz) and real TTs.

Not included: the ATW800/2 and transputer parts, X11R6.3, XView,
sound, MIDI, AMIX and apkg. Details, the licenses and the stock kernel
files are in /usr/local/lib/sp1 in ASV.


LEMU
----

The Atari TT machine in LEMU (-M ataritt) has ports of Hatari's device
logic: the MFPs, the keyboard processor (IKBD), TT video, the clock and
NVRAM, the NCR5380 SCSI and the Riebl card, and the Crazy Dots II (a
Tseng ET4000). Notes: machines/ataritt in the QEMU source.

AI agents (macOS, Linux): in this folder,
  claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge
(on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or
bin/linux-aarch64) lets an agent such as Claude Code see the screen and
use the keyboard, mouse and serial ports of the running VM. See MCP.md
in the QEMU source.

QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see
bin/COPYING). qemu-system-m68k --version names the commit.
Atari System V and TOS belong to their owners. Service Pack 1 is
GPL-2.0, with MIT parts (see above). X11R6.3 and Xcd2 are under the MIT
license.
