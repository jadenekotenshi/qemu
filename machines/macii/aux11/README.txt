A/UX 1.1 on QEMU's Macintosh IIx (68030 and 68882, 32 MB, LEMU's NuBus video card at 1024x768 with 256 colours, SCSI disk)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
A/UX 1.1 is Apple's UNIX of February 1989: System V.2 with BSD parts and the Macintosh Toolbox. It has no Finder: the console is a text screen, and one Macintosh program at a time runs on it.
The IIx starts from its ROM (97221136.rom, Apple's), System 6 starts sash, and sash starts A/UX. It asks two questions (check the root file system? check the file systems?): press Return twice. In about 20 seconds you have login: type root, no password. At TERM = (mac2) press Return.
After a crash, answer y to the questions.
Macintosh programs, from the console: term (terminal windows), qdsamp (QuickDraw) and sample. Cmd-Q quits.
Web: Archaic (github.com/tenox7/archaic), a browser for WRP (github.com/tenox7/wrp). Start wrp on this computer (port 8080), then on the console: archaic. It finds WRP at 10.0.2.2:8080, this computer as A/UX sees it. Type an address in its box and press Return; Cmd-Q quits.
Shells: telnet localhost 32125 (A/UX's telnetd, over the network), or telnet localhost 32025, the Mac's modem port with a login at 9600 baud. Log in as root, no password; at TERM = (vt100) press Return. Both ports listen on this computer only.
Network: Apple's NuBus Ethernet card (A/UX's ae0) on QEMU's user mode NAT. A/UX is 10.0.2.15, this computer is 10.0.2.2, and the default route goes out to the Internet. There is no DNS: put names in /etc/hosts. The kernel has NFS: mount -t nfs HOST:/DIR /mnt, with HOST in /etc/hosts.
Compilers: cc and f77.
Screen: AUX_SCREEN sets its size: 1024x768 (default), 640x480, 832x624 or 1152x870. E.g. AUX_SCREEN=1152x870 ./run.sh, or set AUX_SCREEN=1152x870 before run.cmd.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Shut down with /etc/powerdown as root: A/UX turns the Mac off and QEMU exits. /etc/reboot starts it again.
sash: press Cmd-period many times while the Mac starts to stay at its prompt, sash#. launch starts A/UX. File > Quit goes to the System 6 Finder. Preferences > Booting turns the automatic start off.
The disk is a 100 MB A/UX 1.1 image that goes around. Changed for this kit: 35 files of Installation Disk 06 that it lacked are back (libm.a, /users/start) and its damaged libc.a is replaced, so cc -lm and f77 work; the kernel has Ethernet and NFS; it starts in multi-user mode by itself; Archaic is in /usr/toolboxbin. The files before the changes are /unix.orig, /etc/inittab.orig and /etc/rc.orig.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
