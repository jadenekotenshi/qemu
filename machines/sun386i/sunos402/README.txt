SunOS 4.0.2 on QEMU's Sun386i "Roadrunner" (Intel 386, 16 MB, 1152x900 with 256 colours, SCSI disk, 82586 Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Sun386i (1988) is Sun's first workstation with an Intel processor. It starts from Sun's own boot PROM, revision 4.4 (sun386i_v4.4_bootprom.bin): the Sun logo and a green Start-up bar, then SunOS, and in about 30 s the Login screen.
Log in as sun, password sun386i, for the SunView desktop with the Organizer (the blue file cabinet), Mail and the Help Viewer. root has no password and gets a text screen. telnet localhost 38623 works for sun; type su there for root. The port listens on this computer only.
SunView: the right mouse button on the blue background opens the Desktop menu: Help Viewer, Organizer, Command Windows, Text Editor, Mail, Services, and Exits to log out. The right button on a title bar opens the menu of that window. The Help key is Help on a Sun keyboard; in the QEMU monitor, sendkey help presses it (also again, props, stop, front, open, find).
MS-DOS 3.30: type dos & in a command window for a PC in a window of its own, or dos -w for DOS in the same window. It runs in the virtual 8086 mode of the 386, and sees the Unix files on its drives. Move the pointer into the DOS window, wait a second, then type: SunOS repeats a key without end if it is down while DOS takes the keyboard. To stop that, move the pointer to a command window and press a key.
Installed: SunOS 4.0.1 with all clusters, the 4.0.2 upgrade, and the Developer's Toolkit: cc, dbx, dbxtool, make, the SunView libraries. The games are in /usr/games. /usr is full; /files has 200 MB free.
Monochrome: ./run.sh -M sun386i,mono=on starts the machine with the black and white screen.
Boot PROM: Stop-A (sendkey stop-a in the monitor) stops SunOS and gives the PROM's > prompt. c continues, b boots, h lists the commands. Start with LEMU's own PROM instead: remove -bios sun386i_v4.4_bootprom.bin from run.sh.
Diskettes: change floppy0 /full/path/file.img raw in the monitor puts one in the drive (1.44 MB).
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go. Ctrl-Alt-F is full screen.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: SunOS is 192.168.1.38 (hostname sun386i), the host side is 192.168.1.10, the router and DNS are 192.168.1.1. Names on the Internet need a dot at the end, as in telnet example.com.
An idle SunOS uses a few percent of one host core: QEMU halts the CPU in SunOS's idle loop (-M sun386i,sunos-idle=off turns that off). At the PROM's > prompt it uses a full core.
Shut down: as root, sync, then /usr/etc/halt. When the > prompt comes, type quit in the monitor.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
