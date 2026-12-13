SunSoft INTERACTIVE UNIX System V/386 Release 3.2 Version 4.0 (SunSoft, 1993) on QEMU's ISA PC (486, 16 MB, Tseng ET4000 Super VGA, Sigma Designs LaserView Plus, 504 MB IDE disk, WD8003E Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
It was installed here from its floppies. X11, Easy Windows, Looking Glass and VP/ix come from the 3.0 floppies: no X11 floppies for 4.0 were at hand.
It boots by itself to the Console Login: prompt. Log in as root, no password. The console is the QEMU window, VGA text.
COM1: telnet localhost 20402 gives a second login (tty00).
Network: the WD8003E is on QEMU's user network, the guest is 10.0.2.15. telnet localhost 20403 logs in over TCP/IP. DNS is off (nonameserver in /etc/resolv.conf, for Looking Glass): names come from /etc/hosts.
Installed: the core system with its Maintenance Update, Software Development System 4.0 (cc, as, ld, sdb, lex, yacc, make), LPI-C 2.0 (ANSI C), CodeWatch 5.1.11, Kernel Configuration (kconfig, idbuild), STREAMS, TCP/IP 1.4, NFS 2.2.1, SNMP 1.1, Basic Networking (UUCP), X11 2.0 (X11R4) with the Motif window manager, Easy Windows and the development system, Looking Glass 2.1.2, VP/ix 1.2.1, TEN/PLUS 2.2.5, File Management, Help, Spell, Terminal Utilities, the High Sierra (CD-ROM), XENIX and Very Fast file systems, and the manuals.
X11: type startx on the console. X runs at 1024x768 in 256 colours (Xv256, Tseng ET4000 non-interlaced). The session is INTERACTIVE's Easy Windows in colour: mwm, the Looking Glass desktop with its Desktop Panel, xpcterm and xclock (as icons, bottom left). In Looking Glass, /bin, /usr/bin and /usr/lib have coloured icons: select icons, then pick a colour in the window's Color menu. To quit X, press and hold the left button on the background, choose Quit Easy Windows..., then OK.
LaserView: cp /usr/lib/X11/Xconfig.lvp /usr/lib/X11/Xconfig, then startx gives 1664x1200 in black and white on the Sigma Designs LaserView Plus, and the QEMU window shows it while X runs. Xconfig.et4000 puts the colour screen back.
Looking Glass 2.1.2 (Visix's desktop) has its licence keys; its licence server (vls) starts at boot. If Looking Glass is gone from the screen, type lg & in an xpcterm.
Archaic, a web browser through WRP (https://github.com/tenox7/wrp): run WRP on the host, then archaic 10.0.2.2:8080 & in an xpcterm.
VP/ix runs MS-DOS 3.30 under UNIX: type vpix on the console. Z: is the UNIX file system. Type quit to go back to UNIX.
The disk: / 30 MB, /usr 227 MB, /usr2 225 MB, about 400 MB free.
The clock is the host's local time. The time zone is PST8PDT: change TZ in /etc/TIMEZONE.
The terminal holds the QEMU monitor: change fd0 file.img inserts a 1.44 MB 3.5" floppy image.
Shut down: as root on the console (not from telnet), cd /; shutdown -y -g0 -i0. Wait for "Press any key to reboot." (it comes a second after "The system is down."; quit before it and / needs a file system check at the next boot), then type quit at the (qemu) prompt.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. LEMU added the devices this kit needs: et4000 (Tseng ET4000, 256 colours; with 2 MB up to 1280x1024), laserview (Sigma Designs LaserView Plus), wd8003 (Western Digital WD8003E), the IDE disk's cmd-during-drq and cmd-delay-us, and i8042.kbd-reply-us (the keyboard answers a command after 1 ms, as a real one does, and the mouse's replies do not wait for it).
