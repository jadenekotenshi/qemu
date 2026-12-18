SCO XENIX 3.0 (Microsoft, The Santa Cruz Operation) on QEMU's Lisa 2/10 (68000, 1 MB, 720x364 black and white, 10 MB internal Widget hard disk, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself and starts XENIX's boot program from the internal disk: "boot" and a colon. Press Return: it loads pf(0,0)xenix.
"Type CONTROL-d to proceed with normal startup": press Ctrl-D for multi-user, or Return (root has no password) for single-user system maintenance; leave it with Ctrl-D.
XENIX asks for the time: type it as yymmddhhmm (8412251200 is noon on 25 December 1984) or press Return to keep the one shown. Then the console shows lisa!login:.
Log in as root (no password); the terminal type is lisa (Return). Set a password with passwd root, and add users with mkuser.
Serial B (/dev/tty0b) takes logins too: it is a terminal in the QEMU window, under View; answer vt100 to TERM. Serial A (/dev/tty0a) is disabled, as shipped, and not connected here; enable /dev/tty0a turns its login on.
Installed on the internal disk: the XENIX Operating System (7 diskettes: the run-time system, the utilities with vi, csh and the visual shell vsh, and uucp and Micnet), the Development System (4: cc, as, ld, adb, make, SCCS, lint, lex, yacc and the libraries) and the Text Processing System (4: nroff, troff, eqn, tbl, spell), from the May 1984 release, as SCO's installation guide says.
Also installed: Microsoft Multiplan for XENIX (mp starts it; Q then Y quits) and LYRIX 3.10, SCO's word processor (lyrix; * leaves it). Their activation keys were made for them, with the serial number LEM-000001: the originals are lost.
Keys: the Apple (Command) key is the Control key: Ctrl or the Windows/Command key. Option is Alt. The console has three screens; see console(M) in the XENIX Reference.
Diskettes: the drive takes 400K DiskCopy 4.2 images (.dc42, .image) or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42, and wait two seconds before XENIX reads it. /dev/fd is the diskette, /dev/rfd its raw device: tar xvfb /dev/rfd 16 reads a XENIX distribution diskette (/etc/install installs a set), format formats one. XENIX ejects the diskette when it is done with it; /dev/nfd and /dev/nrfd do not eject. The Lisa writes to the image, so use copies.
Turn the Lisa off: type /etc/haltsys as root (or /etc/shutdown, which warns the users first) and wait for ** Normal System Shutdown **, then press its power button: system_powerdown in the terminal. The Lisa turns off and QEMU exits. While XENIX runs, the power button only prints "power off". quit in the terminal stops QEMU at once, like pulling the plug: XENIX then offers to clean the file system at the next start (answer y).
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is widget.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps each block's 512 bytes of data and its 20-byte tag; XENIX sends ProFile tags, which the image keeps as the Widget's headers. Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), I/O ROM 88 (341-0281-d) and the video state ROM (vidstate.rom) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM, and log in on Serial B with its serial tools (serial1). See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
