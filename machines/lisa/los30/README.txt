Lisa Office System 3.0 on QEMU's Lisa 2/10 (68000, 1 MB, 720x364 black and white, 10 MB internal Widget hard disk, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself, starts from its internal hard disk and within a minute shows the Office System desktop.
Preferences (on the desktop) has no expansion cards and starts up from the internal hard disk; pram.bin keeps that.
Installed on the internal hard disk (the Internal Hard Disk icon): the seven Office System tools, version 3.0 or 3.1 - LisaWrite, LisaCalc, LisaDraw, LisaGraph, LisaList, LisaProject and LisaTerminal - each with its stationery pad ("Paper"), the American Dictionary for LisaWrite's spelling checker, the Clock and the Calculator.
To make a document, open a Paper pad: the Lisa tears off a new sheet; open that. Desk shows the open documents; File/Print > Save & Put Away closes one.
The Lisa's menus open while the mouse button is held down: point, press, move to the item, release.
The Apple (Command) key is Ctrl or the Windows/Command key. Option is Alt.
The tools were copied for this Lisa's serial number, which is in vidstate.rom: keep that file, or they will not open.
Diskettes: the drive takes 400K DiskCopy 4.2 images (.dc42, .image) or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42 puts one in. Take it out from the Lisa, with Housekeeping > Eject Micro Diskette, and put the next one in only after it is out (info block in the terminal shows floppy0 with no file). The Lisa writes to the image, so use copies.
Turn the Lisa off with its power button: type system_powerdown in the terminal. The Lisa puts everything away, turns off and QEMU exits. quit in the terminal stops QEMU at once, like pulling the plug: the Lisa then checks the hard disk at the next start.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is widget.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps the 20-byte tag the Lisa writes beside every block; Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), I/O ROM 88 (341-0281-d) and the video state ROM (vidstate.rom) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> for this kit.
