MacWorks XL 3.0 on QEMU's Macintosh XL (68000, 1 MB, 608x431 black and white with square pixels, 10 MB internal Widget hard disk, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Mac XL tests itself and starts MacWorks XL from its internal hard disk: the Macintosh Finder, with the Hard Disk and its System Folder, within half a minute.
MacWorks XL is Apple's Macintosh system for the Lisa hardware: it runs Macintosh programs of its day. Copy them from 400K Macintosh diskettes to the Hard Disk.
Installed on the hard disk: MacWorks XL 3.0 and the System Folder of its System Disk, as its Hard Disk Install program does, and two Macintosh programs: MacWrite 2.2 and MacPaint 1.5. Open them from the Hard Disk window; File > Quit goes back to the Finder.
macworks-boot.dc42 and macworks-system.dc42 are the MacWorks XL 3.0 diskettes. To set up a hard disk again, start from the boot diskette (Startup From... while the Mac XL tests itself, then the diskette drive), give it the System Disk when it asks, run Hard Disk Install and copy the System Folder to the hard disk.
The mouse has one button. Type at a person's pace: MacWorks queues 20 events and MacWrite draws a character in about 30 ms, so keys sent faster than that by a tool or a paste are lost after the 20th. The Apple (Command) key is Ctrl or the Windows/Command key. Option is Alt.
Diskettes: the drive takes 400K diskettes as DiskCopy 4.2 images (.dc42, .image) with or without tags, or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42 puts one in; dragging its icon to the Trash takes it out. The Mac XL writes to the image, so use copies.
Turn the Mac XL off with Special > Shut Down: it turns off and QEMU exits. quit in the terminal stops QEMU at once, like pulling the plug.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is widget.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps each block's 512 bytes of data and its 20-byte header; Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM 3A (341-0347-a, 341-0346-a), I/O ROM 88 (341-0281-d) and the screen kit's video state ROM (341-0348-a) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> for this kit.
