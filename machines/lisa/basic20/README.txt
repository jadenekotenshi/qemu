Lisa Workshop 2.0 with BASIC-Plus on QEMU's Lisa 2/5 (68000, 1 MB, 720x364 black and white, 5 MB ProFile, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself, starts from the ProFile and within a minute shows the Workshop's command line:
Preferences (S, then P) has the ProFile connected to the parallel port and starts up from it; pram.bin keeps that.
{V2.0} WORKSHOP: FILE-MGR, SYSTEM-MGR, Edit, Run, Pascal, Basic, Cobol, Quit, ?
Type the capital letter of a command: B starts BASIC (Lisa BASIC-Plus 2.0, SVS), F the file manager, E the editor, S the system manager.
In BASIC, programs end with an END line; RUN runs one, BYE goes back to the Workshop.
The Apple (Command) key is Ctrl or the Windows/Command key. Option is Alt.
Diskettes: the drive takes 400K DiskCopy 4.2 images (.dc42, .image) or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42 puts one in. The Lisa ejects it itself; put the next one in only after it is out (info block in the terminal shows floppy0 with no file). The Lisa writes to the image, so use copies.
Turn the Lisa off from the Workshop: Q (Quit), Y, then P (Power_off). The Lisa turns off and QEMU exits. The power button (system_powerdown in the terminal) does nothing at the Workshop's command line. quit in the terminal stops QEMU at once, like pulling the plug.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is profile.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps the 20-byte tag the Lisa writes beside every block; Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), I/O ROM A8 (341-0290-b) and the video state ROM (vidstate.rom) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> for this kit.
