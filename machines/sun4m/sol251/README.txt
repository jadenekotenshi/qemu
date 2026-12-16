Solaris 2.5.1 on QEMU's SPARCstation 20 (sun4m: one SuperSPARC-II, 512 MB, CG14 graphics with the SX accelerator, SCSI disk, Lance network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows the boot (Sun's OpenBoot 2.25, then Solaris) and then the CDE login. Log in as root, no password.
Telnet: telnet localhost 42513, root without a password. The port listens on this computer only.
The terminal holds ttya and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once. NOGRAPHIC=1 ./run.sh starts Solaris without the screen, with the console on ttya in the terminal.
Memory: Solaris sees 448 MB of the 512 MB, as the CG14's VSIMM takes one of the memory slots.
Screen: 1280x1024. The desktop has 256 colours; programs that ask for 24-bit TrueColor get it. Programs that load their own 256 colours (RealPC) make the other windows show wrong colours while they have the focus.
Keyboard and mouse: a Sun type 5 keyboard (US layout) and a Sun mouse. Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go. A window taller than the screen goes under the CDE front panel: Alt-F7, then the arrow keys and Return, moves it.

Installed:
- Solaris 2.5.1 Hardware 11/97 with the Recommended and Y2000 patch clusters (kernel Generic_103640-42).
- 59 SunFreeware packages for Solaris 2.5 in /usr/local: GCC 3.4.2, bash 3.2, zsh 4.2.6, Perl 5.8.8, Vim 7.2, OpenSSH, OpenSSL, curl, wget, rsync, screen, sudo, GNU make, gdb, autoconf, automake, libtool, bison, flex, mutt, lynx and more.
- /dev/random and /dev/urandom from ANDIrand 0.7 (Andreas Maier), which OpenSSL and OpenSSH need: Solaris 2.5.1 has none.
- Adobe Acrobat Reader 5 (acroread), without its forms, JavaScript, highlight and web link plug-ins, which need Solaris 2.6.
- Adobe Photoshop 3.0.1 (photoshop).
- Apple's Macintosh Application Environment 3.0.4 (mae): System 7.5 in a window. Its first start asks you to accept the licence. Special > Shut Down quits it.
- Insignia RealPC (RealPC): a PC in a window. Its licence server starts at boot.
/usr/local/bin and /usr/ccs/bin are on everyone's PATH (/etc/profile, /etc/.login and CDE).
Network is QEMU user mode NAT: le0 has the fixed address 10.0.2.15, gateway 10.0.2.2, DNS 10.0.2.3.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD at SCSI target 6 (c0t6d0). The volume manager mounts it on /cdrom.
Run init 5 as root: Solaris powers off and QEMU exits.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-sparc" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-sparc --version names the commit.
