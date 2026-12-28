NCR UNIX 3.01 (1986) on QEMU's NCR Tower 1632 (68010, 4 MB RAM, 70 MB disk, 5.25" floppy, 2 serial ports)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+) or run.cmd (Windows 10+ x64 or arm64).
The console is your terminal, a VT100 of 80x25 or more. UNIX starts in a second. Log in as root: there is no password.
Some login names are commands: sa (the system administrator's menus), startup (multi-user mode), shutdown, sync, setterm (the terminal type).
Shut down: log in as shutdown and take item 3, Shut Down Immediately. After "You may halt the system" press Ctrl-A X. Without a shutdown, UNIX finds the root file system damaged at the next start: log in as root, then /etc/fsck -y /dev/dsk/0s1.
Installed: all of NCR's Business Module (D509-2043, 17 system floppies), release 3.01.00. It has sh, ed, sed, awk, make, uucp, the printer spooler, cc, as and ld (to link a new kernel). It has no vi, csh, man, C library or games: NCR sold them as the Extension Module (D509-2045), and we do not have it. If you do, please tell us!
Changed after the install: Backspace, Ctrl-C and Ctrl-U work as on today's terminals (NCR: Ctrl-H, DEL and @). NCR's file is /etc/profile.ncr. Added, not from NCR: kermit (C-Kermit 4C) and nethack (NetHack 2.2a).

To see:
Menus: log in as sa. Item 3 adds a user, item 6 has the In-Service Diagnostics, which test the disk while UNIX runs.
Kernel options: sa, then 5 and 4, in single-user mode. Shell Layers (several shells on one terminal, with shl), Swapping, and Additional Error Logging, which lets the Tower start in multi-user mode by itself.
Power failure (macOS, Linux): start with BATTERY=1 ./run.sh. Ctrl-A C, then system_powerdown takes the power away, and system_reset brings it back: "Power Recovery # 1 in progress", and all programs go on. You can also type quit in between, and start with BATTERY=1 ./run.sh again.
Play: nethack. It needs a VT100. S saves the game. Do not touch /usr/lib/nethack/nethack: if it is newer than a saved game, that game is lost.
A second terminal: ./run.sh -serial telnet:127.0.0.1:7132,server=on,wait=off, then telnet 127.0.0.1 7132. It gets its login in multi-user mode.
Floppies: Ctrl-A C, then change floppy0 FILE.img raw. An image has 655360 bytes (80 tracks, 2 sides, 8 sectors of 512). The drive is /dev/rfd70 and /dev/fd70. tar and cpio work on it, and /etc/format -d /dev/rfd70 formats it.
Not emulated: tape, the 8-port serial board, Ethernet. So there is no network.
UNIX takes the time from the disk when it starts. Set it with date MMDDhhmmYY; the year is 19YY.

WINDOW=1 ./run.sh: the console is in a window of its own (macOS, Linux). Shut UNIX down before you close it.
Extra QEMU options are passed through.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code use the serial ports of the running VM. See MCP.md in the QEMU source.
The original floppies: NCR_Tower_1632_UNIX_03.01.00_floppies_1986.zip on osarchive. How to install them: machines/ncr-tower/README.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
