NCR UNIX System V.3 1.01.00 (1988) on QEMU's NCR Tower 32/200 (68020, 8 MB RAM, 150 MB SCSI disk, tape, 4 serial ports)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+) or run.cmd (Windows 10+ x64 or arm64).
The console is your terminal, a VT100 of 80x24 or more. UNIX starts in a few seconds, in multi-user mode. Log in as root: there is no password.
Some login names are commands: va (the Visual Administrator, NCR's menus), setterm (the terminal type), startup and shutdown.
Shut down: /etc/shutdown -y -g0 -i6. The machine then goes off. Without a shutdown UNIX does not go multi-user at the next start: log in as root, then /etc/fsck -y /dev/dsk/60s1 and /etc/init 1.
Do not use system_powerdown in the QEMU monitor: the power switch sometimes does nothing, a bug of NCR's kernel.
Installed: all of NCR's tape. The base system and seven packages: Extensions (vi), Communications (uucp, cu), Software Development (cc, ld, sdb, yacc, lex), System Documentation (man), Miscellaneous, Public Domain (less) and Remote File Sharing.
Changed after the install: Backspace, Ctrl-C and Ctrl-U work as on today's terminals (NCR's file is /etc/profile.ncr). /usr/bin/aclock is a clock made of text, built here with NCR's cc and curses. kermit (C-Kermit 4C) and nethack (NetHack 2.2a) are built here too.

To see:
va: the space bar or a letter moves, Return chooses, keypad 5 turns the help on, keypad 7 ends it. No keypad? Press Esc, then the letters O and u for 5, O and w for 7, O and y for 9 (Go).
Compile: cc -o hello hello.c, or cc -o hello hello.c -lc_s to use the shared C library.
Read: man ls. /etc/RELDEF/1.01.00.rd is NCR's description of this release.
Play: nethack (S saves the game), or /usr/games/pacman, aliens, worms, rain.
Hardware and kernel parameters: /etc/sysdef. The menu va, Configuration, Kernel changes them and links a new kernel.
More terminals: ./run.sh -serial telnet:127.0.0.1:7133,server=on,wait=off, then telnet 127.0.0.1 7133. Up to three more ports: /dev/tty01 to /dev/tty03.
The tape drive holds NCR's installation tape, unixv3.tap. To install UNIX on an empty disk, see machines/ncr-tower32/README.md in the QEMU source.
Not emulated: Ethernet, the floppy, the printer. So there is no network.

Extra QEMU options are passed through. Ctrl-A C is the QEMU monitor, Ctrl-A X ends QEMU.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code use the serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
