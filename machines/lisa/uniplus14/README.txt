UniPlus+ UNIX System V 1.4 (UniSoft, sold by UniPress) on QEMU's Lisa 2/10 (68000, 1 MB, 720x364 black and white, 10 MB internal Widget hard disk, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself and starts UniPlus's boot program from the internal disk: "Standalone boot" and a colon. Type
  w(0,2501)unix
and Return (if the first letters come out garbled, press Return first and type it again). UNIX starts single-user, with a # prompt.
Multi-user: type init 2. /etc/rc asks whether the date is right (y; the Lisa's clock counts years from 1980 to 1995 only), checks the disk and shows login: on the screen and on Serial B.
Log in as root (no password; the Bourne shell) or rootcsh (the C shell). Change root's password with passwd.
Serial B (/dev/tty1) takes logins at 9600 baud: it is a terminal in the QEMU window, under View. Serial A (/dev/tty0) is for cu and uucp and has no login, as shipped; it is not connected here.
Installed on the internal disk: the whole system from the 16 distribution diskettes - the utilities, the C development system (cc, as, ld, lint, lex, yacc, adb), vi, csh, uucp and cu, the lp spooler, Fortran 77 and Pascal - from the UniPress "UNIX V for the Apple Mac XL" set, with UniPress's installation instructions followed.
The distribution's root filesystem diskette (B) was damaged: its /bin, /etc and /dev had been unlinked. They were relinked from the files still on it to install this system; ls7, the columnar ls that rootcsh's .cshrc uses, was lost with it, and /usr/bin/ls7 is a stand-in that runs plain ls.
Keys: the Apple (Command) key is the UNIX Control key: Ctrl or the Windows/Command key. Option is ESC: Alt. The Lisa's CLEAR key, UNIX's DEL (interrupt), is Num Lock. The screen behaves mostly like a VT100 (TERM=vtl).
Diskettes: the drive takes 400K DiskCopy 4.2 images (.dc42, .image) or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42. In UNIX, /dev/s0a is the whole diskette, /dev/rs0a its raw device: tar xvf /dev/rs0a reads a tar diskette, diskformat /dev/rs0a and mkfs1b /dev/s0a 800 make a new one, mount /dev/s0a /t mounts it. eject ejects it; put the next one in only after it is out (info block in the terminal shows floppy0 with no file). The Lisa writes to the image, so use copies.
Turn the Lisa off: type sync twice, then press its power button: system_powerdown in the terminal. UNIX syncs, the Lisa turns off and QEMU exits. quit in the terminal stops QEMU at once, like pulling the plug: run fsck at the next start.
The boot program is serialized to one Lisa: vidstate.rom holds that Lisa's serial number. Keep it, or the boot program stops with "Sorry, but this is not the right computer".
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is widget.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps each block's 512 bytes of data and its 20-byte tag; UniPlus sends ProFile tags, which the image keeps as the Widget's headers. Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), I/O ROM 88 (341-0281-d) and the video state ROM (vidstate.rom, with a serial number set) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM, and log in on Serial B with its serial tools (serial1). See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
