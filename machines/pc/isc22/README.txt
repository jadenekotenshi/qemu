INTERACTIVE UNIX System V/386 Release 3.2 Version 2.2 (INTERACTIVE Systems Corporation, a Kodak company, 1990) on QEMU's ISA PC (486, 16 MB, ET3000 Super VGA, Sigma Designs LaserView Plus, 504 MB IDE disk, WD8003E Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
It was installed here from its 73 floppies, the "ARCHITECH Workstation Developer" set.
It boots by itself to the Console Login: prompt. Log in as root, no password. The console is the QEMU window, VGA text.
COM1: telnet localhost 20222 gives a second login (tty00).
Network: the WD8003E is on QEMU's user network, the guest is 10.0.2.15. telnet localhost 20223 logs in over TCP/IP. DNS is off (nonameserver in /etc/resolv.conf, for Looking Glass): names come from /etc/hosts.
Installed: the core system, Software Development System (cc, as, ld, sdb, lex, yacc, make), Kernel Configuration (idbuild), STREAMS, TCP/IP 1.2, NFS 2.1, Basic Networking (UUCP), X11 1.1 (X11R3, with the INTERACTIVE Motif window manager), VP/ix 1.2, TEN/PLUS, Text Processing, File Management, Help, Spell, Terminal Utilities and the manuals.
X11: type startx on the console. X runs at 1024x768 in 16 colours on the ET3000 (Xvga, Orchid ProDesigner). /.xinitrc starts the Motif window manager (mwm), a clock, two xterms and Looking Glass; /.Xdefaults has the colours. The keyboard goes to the window under the pointer. To quit X, type exit in the xterm at the bottom left (login).
LaserView: cp /usr/lib/X11/Xconfig.lvp /usr/lib/X11/Xconfig, then startx gives 1664x1200 in black and white, and the QEMU window shows it while X runs. Xconfig.et3000 puts the 16 colours back, Xconfig.vga is 640x480.
Looking Glass 2.1.2 (Visix's desktop, from the 3.0 floppies, with licence keys) starts with X. Its Desktop Panel holds X11 games and tools (puzzle, xcalc, xeyes, xmille, xsol...). Its icons stay black and white: colour icons need 256 colours. If it stops with "Cannot initialize File System Server", /.xinitrc starts it again. When X ends, /.xinitrc stops it so that it gives its licence back. If lg says the maximum number of users is reached, a killed lg still holds the licence: kill vls, then start /usr/bin/X11/vls -q again.
Archaic, a web browser through WRP (https://github.com/tenox7/wrp): run WRP on the host, then archaic 10.0.2.2:8080 & in an xterm. Its source is in /usr2/archaic.
VP/ix runs MS-DOS 3.30 under UNIX: type vpix on the console. Z: is the UNIX file system. Type quit to go back to UNIX.
The disk: / 29 MB, /usr 225 MB, /usr2 226 MB, about 417 MB free.
The clock is the host's local time. The time zone is EST5EDT: change TZ in /etc/TIMEZONE.
The terminal holds the QEMU monitor: change fd0 file.img inserts a 1.2 MB 5.25" floppy image.
Shut down: as root on the console (not from telnet), cd /; shutdown -y -g0 -i0. Wait for "Press any key to reboot." (it comes a second after "The system is down."; quit before it and / needs a file system check at the next boot), then type quit at the (qemu) prompt.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. LEMU added the devices this kit needs: et3000 (Tseng ET3000 high-resolution modes), laserview (Sigma Designs LaserView Plus), wd8003 (Western Digital WD8003E), the IDE disk's cmd-during-drq, and i8042.kbd-reply-us (the keyboard answers a command after 1 ms, as a real one does).
