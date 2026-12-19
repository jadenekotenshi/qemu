Arthur 1.20 on an Acorn Archimedes 420 (ARM2 at 8 MHz, 2 MB, VIDC1a video and 8-channel sound, an 800 KB floppy drive and a 20 MB ST506 hard disc on the Hitachi HD63463)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The A420 starts from its ROM (arthur120.rom, Acorn's Arthur 1.20 of 25 September 1987) to the Arthur desktop. The hard disc (ADFS drive 4, "HardDisc4", hd.qcow2) is 20 MB, Acorn's 20 MB ST506 shape: 615 cylinders, 4 heads, 32 sectors of 256 bytes, formatted with Acorn's HFORM 1.72 in Arthur's old map format. It holds the contents of the Arthur 1.20 Welcome disc (Apps, Fonts, Game, Icons, Library, Modules, Tutorials, Utilities), and HFORM in Library, where the A440's disc kept it.
cmos.bin keeps the settings (*Configure); the kit's are: desktop at start (Language 3), mode 12, Caps Lock off, one floppy drive, one hard disc, ADFS drive 4, sound on.
The floppy drive starts empty. floppies/ holds the Arthur 1.20 Welcome disc (welcome.adf). To put it in, type in the terminal: change floppy0 floppies/welcome.adf  (eject floppy0 empties the drive). ADFS L and D disc images (640 KB and 800 KB .adf) work; Arthur does not read E or F discs.
On the desktop, click the floppy or hard disc icon at the bottom left to open it; Exit (bottom right) leaves for the * prompt; system_reset in the terminal restarts into the desktop. The middle mouse button is Menu; on a two-button mouse or a laptop, the Menu key or the left Windows/Command key is Menu too.
The Archimedes keyboard has @ over 2 and " over ', as on a US keyboard.
To format the hard disc again, at the * prompt: BASIC, then CHAIN "Library.HFORM" (this destroys everything on it).
Serial port (6551) and printer port: give them a QEMU character device, e.g. ./run.sh -serial tcp:127.0.0.1:4555,server=on,wait=off -parallel file:printer.txt.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once. Arthur has no shut down: close the window or type quit when the drive light is off.
The ARM2 runs at a fixed pace (-icount): Arthur times the processor when it starts and would otherwise see a nonsense speed.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-arm" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM, and change floppies. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-arm --version names the commit.
