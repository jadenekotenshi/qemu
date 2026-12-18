A/UX 2.0 on QEMU's Macintosh IIx (68030 and 68882, 32 MB, Apple Macintosh Display Card 8*24, SCSI disk)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The IIx starts from its ROM (97221136.rom, Apple's; the 8*24 card has its own, 341-0868.bin), the Mac OS partition starts A/UX, and in about 20 seconds the A/UX login window comes up. Log in as root, no password: type root, press Return twice.
Screen: AUX_MONITOR picks the monitor on the 8*24 card. 3 (default): the Two-Page Monochrome Monitor, 1152x870 black and white. 0: the 21" colour monitor, 1152x870 (white looks cream: the card sets that monitor's gamma). 6: the 13" colour monitor, 640x480. E.g. AUX_MONITOR=6 ./run.sh, or set AUX_MONITOR=6 before run.cmd.
Shells: CommandShell in the Apple menu, telnet localhost 32123 (A/UX's telnetd, over the network), or telnet localhost 32023, the Mac's modem port with a login at 9600 baud. Log in as root, no password; at TERM = (vt100) press Return. Both ports listen on this computer only.
Network: Apple's NuBus Ethernet card (A/UX's ae0) on QEMU's user mode NAT. A/UX is 10.0.2.15, this computer is 10.0.2.2, QEMU answers DNS at 10.0.2.3, and the default route goes out to the Internet.
Web: Archaic (github.com/tenox7/archaic), a browser for WRP (github.com/tenox7/wrp). Start wrp on this computer (port 8080), then in CommandShell: /usr/local/bin/archaic. It finds WRP at 10.0.2.2:8080, this computer as A/UX sees it. Type an address in its box and press Return; Cmd-Q quits. Pictures are black and white on the default monitor. For colour: AUX_MONITOR=0 or 6, then in the Finder Control Panel > Monitors > Colors, 256.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Shut down with Special > Shut Down in the Finder, or /etc/powerdown as root. A/UX then turns the Mac off and QEMU exits.
If the screen stays grey with no pointer at start, the ROM hit a fault (rare): type system_reset in the terminal.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
