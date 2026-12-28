UniStride 2.1 (1987), a UNIX System V Release 2 with BSD networking, on QEMU's Stride 440 (68010, 4 MB RAM, 89 MB hard disk, floppy, tape, 10 serial ports)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+) or run.cmd (Windows 10+ x64 or arm64).
The console is your terminal, a VT100 of 80x24. UNIX starts in about 10 seconds, in multi-user mode. Log in as root: there is no password.
Shut down: cd /; sync; halt -q. You then see the > prompt of the Stride's ROM. Ctrl-A X ends QEMU, IH starts UNIX again.
Without a shutdown, the next start repairs the disk and can restart the machine one time.
Installed: all of the UniStride tape: the C compiler, man pages, games, public sources, and the files to build a kernel, with the source of its drivers.
Changed after the install: UNIX starts in multi-user mode (was single-user), the network is on (/etc/rc.local, /etc/hosts), the console is a VT100 (was a Wyse 50), and Backspace, Ctrl-C and Ctrl-U work as on today's terminals. The first files are /etc/inittab.stride, ttytype.stride, profile.stride, rclocal.stride and hosts.stride. An old password file with real names from 1986, /etc/opasswd, is removed.

To see:
Play: ls /usr/games. trk (Star Trek), qix, backgammon, worms, phantasia, sail, hunt.
Compile: cc -O -o hello hello.c
Read: man ls. /Changelog is Stride's list of changes in this release.
Network: on, through QEMU's NAT. The guest is 10.0.2.15. From your computer: telnet 127.0.0.1 4423. Out of the guest: telnet, by address or by a name in /etc/hosts (there is no DNS). ftp out of the guest does not work through NAT. A LAN, or two Strides on one cable: see machines/stride/README.md in the QEMU source.
Tapes: ncrtape reads NCR Tower tapes, suntape reads Sun tapes. Their sources are in /usr/src/local (co -p FILE,v shows one).
More terminals: ./run.sh -serial null -serial telnet:127.0.0.1:7134,server=on,wait=off, then telnet 127.0.0.1 7134.
The p-System: halt UNIX, press Ctrl-A C, type change floppy0 psystem.img raw, press Ctrl-A C again, then type IF at the > prompt. It has the editor and the filer. IH goes back to UNIX. If it stops with an error on a slow computer, start with ./run.sh -icount shift=6.
To install UniStride on an empty disk, see machines/stride/README.md in the QEMU source.
Not emulated: the floating-point chip, the graphics board, the printer.

Extra QEMU options are passed through. Ctrl-A C is the QEMU monitor, Ctrl-A X ends QEMU.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code use the serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
