Lisa Office System 2.0 on QEMU's Lisa 2/5 (68000, 1 MB, 720x364 black and white, 5 MB ProFile, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself, starts from the ProFile and within a minute shows the Office System desktop.
Preferences (on the desktop) has the ProFile connected to the parallel port and starts up from it; pram.bin keeps that.
Installed on the ProFile (the Disk icon): the seven Office System tools, version 2.0 - LisaWrite, LisaCalc, LisaDraw, LisaGraph, LisaList, LisaProject and LisaTerminal - each with its stationery pad ("Paper") and, but for LisaTerminal, a folder of examples from its diskette, and the Empty Folders pad.
To make a document, open a Paper pad: the Lisa tears off a new sheet; open that. File/Print > Save & Put Away closes it.
To select several icons, drag a rectangle around them, or use Edit > Select All Icons.
LisaGuide, the Lisa's interactive tutorial, runs from its own diskette, lisaguide.dc42: start the Lisa and, while it tests itself, type change floppy0 lisaguide.dc42 in the terminal. The Lisa starts LisaGuide instead of the desktop (it takes a minute and a half to load). Turn the Lisa off to leave it.
The Lisa's menus open while the mouse button is held down: point, press, move to the item, release.
The Apple (Command) key is Ctrl or the Windows/Command key. Option is Alt.
The tools were copied for this Lisa's serial number, which is in vidstate.rom: keep that file, or they will not open.
Diskettes: the drive takes 400K DiskCopy 4.2 images (.dc42, .image) or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42 puts one in. Take it out from the Lisa, with Housekeeping > Eject Diskette, and put the next one in only after it is out (info block in the terminal shows floppy0 with no file). The Lisa writes to the image, so use copies.
Turn the Lisa off with its power button: type system_powerdown in the terminal. The Lisa puts everything away, turns off and QEMU exits. quit in the terminal stops QEMU at once, like pulling the plug: the Lisa then checks the ProFile at the next start.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is profile.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps the 20-byte tag the Lisa writes beside every block; Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), I/O ROM A8 (341-0290-b) and the video state ROM (vidstate.rom) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> for this kit.
