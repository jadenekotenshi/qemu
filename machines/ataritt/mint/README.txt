FreeMiNT 1.19 on an Atari TT030, in LEMU (QEMU)
===============================================

An Atari TT030: 68030 with MMU, 68882 FPU, 10 MB ST-RAM, 256 MB TT-RAM,
TOS 3.06, a Crazy Dots II colour graphics card (Tseng ET4000) next to
the TT's own screen, and a 3.9 GB SCSI disk with FreeMiNT 1.19 (a
multitasking, Unix-like kernel for the Atari, with memory protection),
the XaAES desktop system, the TeraDesk desktop, and SpareMiNT 2: 240
Unix packages (bash, GCC 13, Perl, Python, vim, git, OpenSSH, curl...).
An EtherNEC network card on the cartridge port connects it to the
internet through QEMU's user networking (NAT).

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with
glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
You need nothing else.


Start
-----

- TOS starts, then the AUTO folder: NVDI, then FreeMiNT. It checks the
  ext2 disk (F:), starts the network and the services, then XaAES with
  the TeraDesk desktop, in under a minute.
- You are root. There is no login and no password.
- The mouse is seamless: once the desktop is up, the pointer moves in
  and out of the window with no grab. Before the desktop, click in the
  window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it
  go. MOUSE=grab ./run.sh (Windows: set MOUSE=grab) turns seamless off.
- XaAES menus open when the pointer is over the menu title: move to the
  title, then click the item. A click on the title closes the menu.
- The first menu lists the running programs: pick one to bring it to
  the front. Keys go to the program in front.
- The desktop has icons for NetSurf, Shell and HighWire. Shell opens
  bash in a window of TosWin2, the terminal (it runs from the start).
  Also: TosWin2 in the first menu, then its File > Start shell.
- Shut down: in TeraDesk, File > Quit/Shutdown (Ctrl-Q) > Shutdown.
  Wait for "System halted", then close the window. halt in the shell
  does nothing under XaAES. A hard stop leaves F: unclean; the next boot
  checks it (takes a few minutes).
- Extra QEMU options are passed through, e.g.
  ./run.sh -display vnc=127.0.0.1:1
- macOS: if the binary is blocked, run xattr -cr . in this folder.


Screen
------

  ./run.sh        run.cmd        the Crazy Dots II colour card, 2 windows
  ./run.sh high   run.cmd high   TT high, 1280x960 mono

- XaAES runs on the card (the first window), in 1280x1024 with 256
  colours. The second window is the TT's own screen.
- The NVDI resolution menu shows for 5 seconds at each boot: pick
  colours and size, or wait for the last choice. Left Shift skips it.
  Modes: 1024x768, 1152x864, 1280x768, 1280x800, 1280x1024 and
  1600x1200 in 256 colours, 800x600 and 1024x768 in 32K and 65K,
  640x480 in 16M.
- NetSurf needs 32K or 65K colours: pick 65K and 1024x768 in the menu.
  In 256 colours its text is unreadable. HighWire works in 256 too.
- This card has 2 MB (the real one 1 MB): -M ataritt,vme-video-mb=2.


Disk
----

mint.qcow2 has 4 partitions; the hard disk driver is CBHD 5.02.

- C: (FAT, 128 MB) TOS: NVDI 5, C:\MINT\1-19-3A7 (the kernel, MINT.CNF,
  XaAES, the drivers). Geneva, NeoDesk and STinG of the TOS kit are put
  away in C:\AUTO.TOS and C:\ACC.TOS.
- D: and E: (FAT) the GEM programs of the TOS kit
  (ataritt-tos306-ultimate-lemu). Many were not tried under XaAES.
  D:\HIGHWIRE: HighWire 0.4.9, a web browser.
- F: (ext2, 3 GB) the Unix tree: /bin, /etc, /usr, /opt, /root, /tmp...
  are links to F:. ext2 has long names, upper and lower case and Unix
  permissions; the FAT drives have 8.3 names.
- /opt/GEM: TeraDesk, TosWin2 (terminal; shell.tos starts bash in
  it), QED (editor), NetSurf (web browser), COPS, GlueSTiK, gemkfat,
  fsetter, nohog2, mgw.


Software
--------

- SpareMiNT 2 (github.com/AtarianComputing/sparemint, the 68020 set):
  rpm -qa lists them. rpm installs more (rpm -ivh FILE.rpm).
- NetSurf (/opt/GEM/netsurf/ns020.app, a CI build of December 2026):
  CSS, pictures, fonts. See Known problems for https.
- HighWire 0.4.9 (D:\HIGHWIRE\HIGHWIRE.APP), http only. Click in the
  address field, Esc clears it.
- lynx and links: web browsers in the terminal, with https.
- gcc, g++, make, perl, python3, git, vim, nano, mc, screen, zsh,
  ssh, curl, wget, rsync, minicom, lrzsz, zip, unzip.


Network
-------

- EtherNEC (an NE2000 on the cartridge port) with the ENEC3 driver of
  Thomas Redelberger's EtherNE (GPL; C:\MINT\1-19-3A7\ENEC3.XIF):
  interface en0, set up in /etc/rc.d/00network.
- The TT is 192.168.1.124/24, the gateway 192.168.1.1, DNS 192.168.1.3.
  run.sh makes QEMU's NAT use this net, whatever your own network is.
  192.168.1.1 also reaches your computer's own 127.0.0.1.
- sshd runs. At the first boot it makes its host keys first, in the
  background (about 7 minutes). Set a root password with passwd, then
  FWD=tcp:127.0.0.1:2222-:22 ./run.sh and ssh -p 2222 root@127.0.0.1.
  Comma separate more forwards.


Serial gateway (Modem 1)
------------------------

Modem 1 (u:/dev/modem1 in MiNT) is the LEMU serial gateway: a "lemu>"
prompt, like a BBS or a modem, with file transfers (ZMODEM, YMODEM,
XMODEM, Kermit), telnet and ssh. Its folder for file transfers is files
here (BBS_DIR=/path ./run.sh for another).


Known problems
--------------

- NetSurf opens http pages, but not https: its OpenSSL 4.1.1 stops
  with "internal error" before it says hello to the server. curl,
  wget, lynx and links (OpenSSL 3.5 of SpareMiNT) do https.
- No sound and no floppy drive.


LEMU
----

The Atari TT machine in LEMU (-M ataritt) has ports of Hatari's device
logic: the MFPs, the keyboard processor (IKBD), TT video, the clock and
NVRAM, the NCR5380 SCSI; the EtherNEC and the Crazy Dots II are LEMU's.
Notes: machines/ataritt in the QEMU source.

AI agents (macOS, Linux): in this folder,
  claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge
(on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or
bin/linux-aarch64) lets an agent such as Claude Code see the screen and
use the keyboard, mouse and serial ports of the running VM. See MCP.md
in the QEMU source.

QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see
bin/COPYING). qemu-system-m68k --version names the commit.
TOS and the programs on the disk belong to their owners.
