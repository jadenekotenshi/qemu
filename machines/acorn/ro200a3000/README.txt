RISC OS 2.00 on a BBC A3000 (ARM2, 4 MB, VIDC1a video and 8-channel sound, one 800 KB floppy drive, ICS ideA IDE card with a 500 MB hard disc)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The A3000 starts from its ROM (riscos200.rom, Acorn's RISC OS 2.00) and boots from the hard disc (IDEDisc4, hd.qcow2) to the desktop in a few seconds. The disc is on an emulated ICS (Ian Copestake Software) ideA IDE card for the A3000's internal slot; its ROM, ics-ide.rom, holds the IDEFS filing system, so nothing has to be loaded from disc. cmos.bin keeps the settings (*Configure); the kit's are: desktop at start, mode 12, Caps Lock off, one floppy drive, boot from IDEFS drive 4.
The hard disc holds, as RISC OS 2 had it on a hard disc: !System and !Fonts in the root, run by the boot file $.!Boot at start-up; the applications of the RISC OS 2.00 discs in Apps1, Apps2, Extras and Support; and ICS's IDE utilities (!IDEFormat, !IDEIdent and others) in ICSUtils.
The floppy drive starts empty. floppies/ holds the RISC OS 2.00 discs (apps1.adf, apps2.adf, extras.adf, support.adf) and the ICS utilities disc (icsutils.adf). To put one in, type in the terminal: change floppy0 floppies/extras.adf  (eject floppy0 empties the drive). Other ADFS D, E or L disc images (.adf) work the same way.
Click a drive icon on the icon bar to open the disc (:0 the floppy, IDEDisc4 the hard disc). F12 gives the * command line at the bottom of the screen; Return on an empty line goes back to the desktop. The middle mouse button is Menu; on a two-button mouse or a laptop, the Menu key or the left Windows/Command key is Menu too.
Serial port (6551) and printer port: give them a QEMU character device, e.g. ./run.sh -serial tcp:127.0.0.1:4555,server=on,wait=off -parallel file:printer.txt. In RISC OS, *FX 3,1 copies screen output to the serial port and *FX 2,1 takes input from it; *FX 5,1 selects the printer port, Ctrl-B starts printing what goes to the screen and Ctrl-C stops it.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once. RISC OS has no shut down: close the window or type quit when the drive light is off.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-arm" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM, and change floppies. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-arm --version names the commit.
