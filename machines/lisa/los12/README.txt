Lisa Office System 1.2 on QEMU's Lisa (the Lisa 1 of 1983: 68000, 1 MB, 720x364 black and white, 5 MB ProFile, two Twiggy 860K diskette drives)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself, starts from the ProFile and within a minute shows the Office System desktop. Preferences has the ProFile connected to the parallel port and starts up from it; pram.bin keeps that. Without pram.bin the Lisa still starts from the ProFile, but the Office System then saves the upper diskette drive as the startup disk, and the next start asks for a diskette: in Preferences, connect the ProFile under Device Connections, then choose it under Startup.
Installed on the ProFile, from the Office System 1.2 diskettes, with the 1.0 tools: LisaWrite, LisaDraw, LisaGraph and LisaProject, version 1.0 - each with its stationery pad ("Paper") and its folder of examples - the Calculator, the Clock and the Empty Folders pad. LisaCalc, LisaList and LisaTerminal 1.0 are not included.
To make a document, open a Paper pad: the Lisa tears off a new sheet; open that. File/Print > Save & Put Away closes it.
The ProFile's window shows its icons one on top of another until View > Straighten up Icons; View > Alphabetical lists them.
The Lisa's menus open while the mouse button is held down: point, press, move to the item, release.
The Apple (Command) key is Ctrl or the Windows/Command key. Option is Alt.
The tools were copied for this Lisa's serial number, which is in vidstate.rom: keep that file, or they will not open.
Diskettes: the drives take Twiggy diskettes as DiskCopy 4.2 images (.dc42, as made by Sigma Seven's BLU), or raw 871,424-byte images. floppy0 is the upper drive, floppy1 the lower one; in the terminal, change floppy1 mydisk.dc42 puts one in. To take one out, press the drive's eject button: eject floppy1 in the terminal (it answers that the drive is locked); the Lisa puts the diskette's documents away and ejects it. Put the next one in only after it is out (info block in the terminal shows the drive with no file); eject -f pulls a diskette out at once, like yanking it. The Lisa writes to the image, so use copies. The Twiggy is slow: loading a tool from one takes minutes, as it did.
LisaGuide 1.0, the Lisa's interactive tutorial, runs from its own diskette, lisaguide.dc42: start the Lisa and, while it tests itself, type change floppy0 lisaguide.dc42 in the terminal. The Lisa starts from the ProFile and opens LisaGuide instead of the desktop (it takes about three minutes to load). The diskette is not a startup disk: started from it (Startup From, the upper drive), the Lisa ejects it and stops with error 10735. Turn the Lisa off to leave LisaGuide.
Turn the Lisa off with its power button: type system_powerdown in the terminal. The Lisa puts everything away, ejects the diskettes, turns off and QEMU exits. quit in the terminal stops QEMU at once, like pulling the plug: the Lisa then checks the ProFile at the next start.
The clock shows a year in the 1980s or 1990s: the Lisa's clock counts years from 1980 to 1995 only.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is profile.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps each block's 512 bytes of data and its 20-byte tag; Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), the Twiggy I/O ROM (341-0138f.bin) and the video state ROM (vidstate.rom) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> for this kit.
