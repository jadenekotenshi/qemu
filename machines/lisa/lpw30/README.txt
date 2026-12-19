Lisa Pascal Workshop 3.0 with BASIC 3.0 on QEMU's Lisa 2/10 (68000, 1 MB, 720x364 black and white, 10 MB internal Widget hard disk, 400K micro diskette)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The Lisa tests itself, starts from its internal hard disk and within a minute shows the Workshop's command line:
Preferences (S, then P) has no expansion cards and starts up from the internal hard disk; pram.bin keeps that.
{V3.0} WORKSHOP: FILE-MGR, SYSTEM-MGR, Edit, Run, Debug, Pascal, Basic, Quit, ?
Type the capital letter of a command: E the editor, P the Pascal compiler, B BASIC, R runs a program (the Linker, the utilities, your own), F the file manager, S the system manager. ? shows the less used commands.
Installed on the internal hard disk (-upper-, the prefix): all nine Workshop 3.0 diskettes - the system, the Pascal compiler and code generator, the assembler, the linker, the editor, the debugger, the utilities (Compare, Diff, Find, PasMat, SegMap, xref and more), the ToolKit libraries, the QuickDraw and QuickPort examples and the Macintosh cross tools (MAC/MacCom, MAC/RMaker) - and Lisa BASIC 3.0 (SVS), the add-on that runs from the Workshop's Basic command.
A Pascal program: E, open stationery with File > Tear Off Stationery (Return takes Paper), type it, File > Save & Put Away gives it a name (say hello), Apple-Q leaves the editor. P compiles hello.text (Return for no listing and hello.obj). R linker links it: input files hello and iospaslib, then Return, Return, and an output name such as hellox. R hellox runs it.
In BASIC, programs end with an END line; RUN runs one, BYE goes back to the Workshop.
The editor's menus open while the mouse button is held down: point, press, move to the item, release.
The Apple (Command) key is Ctrl or the Windows/Command key. Option is Alt.
Diskettes: the drive takes 400K DiskCopy 4.2 images (.dc42, .image) or raw 409,600-byte images. In the terminal: change floppy0 mydisk.dc42 puts one in; it is -lower- in the Workshop. F, then U (Unmount) and -lower ejects it; put the next one in only after it is out (info block in the terminal shows floppy0 with no file). The Lisa writes to the image, so use copies.
Turn the Lisa off from the Workshop: Q (Quit), Y, then P (Power_off). The Lisa turns off and QEMU exits. The power button (system_powerdown in the terminal) does nothing at the Workshop's command line. quit in the terminal stops QEMU at once, like pulling the plug.
The clock shows a year in the 1980s or 1990s: the Lisa's clock counts years from 1980 to 1995 only.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The hard disk is widget.aif, an AaruFormat image (https://github.com/aaru-dps/Aaru) that keeps the 20-byte tag the Lisa writes beside every block; Aaru and other AaruFormat tools open it.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
ROMs: boot ROM H (341-0175-h, 341-0176-h), I/O ROM 88 (341-0281-d) and the video state ROM (vidstate.rom) are Apple's.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> for this kit.
