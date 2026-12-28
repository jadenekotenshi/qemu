RISC/os 4.52 on LEMU's MIPS RS2030 workstation (R2000A, 16 MB, 1280x1024 with 256 colours, SCSI disk, Am7990 Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Boot: it starts by itself. The PROM tests the machine for about half a minute, then loads sash and the RISC/os kernel.
When RISC/os asks "To fsck only dirty ones, type 'yes' within 5 seconds", type yes, or it checks every file system.
A few minutes later the RISCwindows login comes up. Log in as root, password root.
To stop at the PROM prompt >> instead: press Ctrl-C in the QEMU window when it says "Autoboot: Waiting to load". There, type boot, and at sash: boot -f dksd(0,0,0)unix
Desktop: RISCwindows 4.00 (1991), MIPS's X11R4 with OSF/Motif: mwm, xterm, psview, xalarm, the Motif demos in /usr/RISCwindows4.0/demos. The right button on the desktop opens the mwm menu.
MIT X11R5 is installed too, Axel Muhr's build for RISC/os (geekdot.com, 2018), with twm and the R5 clients. As root: /usr/X11/switch X11R5 and reboot. /usr/X11/switch RISCwindows4.0 goes back.
GNU tools in /usr/local/bin, built for this kit: gcc 2.95.3 and 3.0.4 (gcc3, g++3) for C and C++, make 3.80 (gmake), bash 2.05b, coreutils 5.0, tar 1.14 (gtar), gzip, bzip2, zip, grep, sed, gawk, diff, patch, find, less, m4, bison, screen, wget and ncurses. They come after RISC/os's own in root's PATH, so ls, make and tar are still MIPS's. pgcc and bgcc are gcc for the POSIX and BSD environments.
Web browsers: archaic (Archaic 0.14) shows today's web through WRP, the Web Rendering Proxy (https://github.com/tenox7/wrp), running on this computer on port 8080: archaic finds it at 192.168.1.10:8080. Mosaic (NCSA Mosaic 2.7b5) shows plain HTTP sites, such as http://info.cern.ch/.
X11 apps in /usr/local/bin, built for this kit: the editors xcoral 3.14 and NEdit 5.1.1, xfig 3.2.3a (with transfig/fig2dev 3.2.3), tgif 4.2.5, XPaint 2.5.1, xpdf 0.90, xli 1.16, xearth 1.1, the xfm 1.3.2 file manager, rxvt 2.6.2 and rclock, xlockmore 4.15, xdaliclock 2.17, xmountains 2.5, and the games xboing 2.4, xgalaga 2.0.34, xjewel 1.6, xroach 4.0 and xfishtank 2.2. Start them from an xterm. With 16 MB of memory, run only a few at a time.
SimCity: Micropolis (DUX Multi Player SimCity 4.0 for X11, https://github.com/tenox7/micropolis-legacy), built for this kit, with the SimCity 2.17 cities and pictures, in /usr/SimCity. Start it from an xterm: cd /usr/SimCity; ./SimCity. mwm asks for a click to place a new window. No sound.
Shells: an xterm on the desktop, the terminal (the serial port tty1, with a login), or telnet localhost 41623 (it listens on this computer only).
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal: Ctrl-A C switches between tty1 and the QEMU monitor. Ctrl-A X stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: RISC/os is 192.168.1.250 (hostname riscos), the host side is 192.168.1.10, and QEMU is the router at 192.168.1.1. Names resolve through QEMU's DNS at 192.168.1.1 (/etc/resolv.conf, and "host: files dns" in /etc/vis.conf).
The clock chip keeps no year: RISC/os takes it from the root file system, so the year shows as 1998.
Shut down as root with /etc/init 0. When the screen says "The system is down.", close the window or press Ctrl-A X in the terminal.
Speed: -icount shift=6 runs the R2000 about as fast as a real RS2030 (16.67 MHz). The PROM needs it.
Not there yet: the SCSI tape, the floppy, and a printer on the parallel port.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit. Notes: machines/rc2030/README.md.
