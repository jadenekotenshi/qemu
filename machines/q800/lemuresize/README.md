# LEMU Resize

A Mac OS program for LEMU's NuBus video card with `resize=on`: the Mac
screen follows the size of the QEMU window. For Mac OS 7.5 and later
(the Display Manager) and A/UX 3.1.1. Also for Mac OS 9 on mac99,
with `-device VGA,resize=on` and LEMU's qemu_vga.ndrv
([machines/mac99/qemuvga](../../mac99/qemuvga/README.md)).

- Install: copy `LemuResize.bin` (MacBinary) into the Mac's
  `System Folder:Extensions`, then restart. It is a background-only
  program: no window, no menu. With hfsutils and the VM off:
  `hmount macos.img; hcopy -m LemuResize.bin ':System Folder:Extensions:'; humount`.
- A/UX: copy `LemuResizeAUX.bin` in (rcp, ftp), then as root
  `fcnvt -s LemuResizeAUX.bin "/mac/sys/System Folder/Startup Items/LemuResize"`,
  and Special > Logout. A/UX starts applications only, not extensions.
- Start QEMU with `-device nubus-lemufb,width=W,height=H,resize=on` and
  `-display sdl`.
- How it works: QEMU tells the card the window's size. Twice a second
  LEMU Resize asks the card with a Status call (csCode 0x4C52) whether
  the screen should change. If so, the card has made a screen mode of
  that size, and the front program switches to it with the Display
  Manager, as Monitors does: LEMU Resize puts a small GetNextEvent filter
  in the system heap for that, so the menu bar and every window are
  drawn again.
- A window in front that covers the whole screen below the menu bar,
  such as MachTen's X11 (XMachTen) or a game, draws into the screen with
  the size it had when it started: the switch waits until it is gone.
  Zoomed windows leave a margin, so they don't count.
- Without the Display Manager (A/UX's Toolbox is System 7.0.1) it reads
  the card's registers instead: the mode in use takes the window's size
  in place, the depth stays (deeper ones that don't fit leave the mode
  until it is smaller again), and LEMU Resize sets the screen's globals,
  ports, menu bar and A/UX's kernel cursor to the new size. The card is
  back at its start size after a reset.
- A/UX's Toolbox starts the card in grays when the System file's 'scrn'
  resource (Monitors writes it) doesn't describe it at its start size: no
  entry for the card, or Monitors saved it at another size. Then LEMU
  Resize switches it to colour. Grays chosen in Monitors at the start size
  stay.
- On a card without `resize=on`, or another card, it does nothing.
- Mac OS 9 (HFS+): hfsutils can't write the disk. Put `hcopy -m` of it
  on a small HFS image (`hformat`), insert that as a CD (Mac OS 9 mounts
  it), and drag LemuResize onto the System Folder.
- Build: `sh build.sh` (Docker, the Retro68 image). It writes
  `LemuResize.bin` and `LemuResizeAUX.bin`.
