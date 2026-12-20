# LEMU Resize

A Mac OS program for LEMU's NuBus video card with `resize=on`: the Mac
screen follows the size of the QEMU window. For Mac OS 7.5 and later
(the Display Manager).

- Install: copy `LemuResize.bin` (MacBinary) into the Mac's
  `System Folder:Extensions`, then restart. It is a background-only
  program: no window, no menu. With hfsutils and the VM off:
  `hmount macos.img; hcopy -m LemuResize.bin ':System Folder:Extensions:'; humount`.
- Start QEMU with `-device nubus-lemufb,width=W,height=H,resize=on` and
  `-display sdl`.
- How it works: QEMU tells the card the window's size. Twice a second
  LEMU Resize asks the card with a Status call (csCode 0x4C52) whether
  the screen should change. If so, the card has made a screen mode of
  that size, and the front program switches to it with the Display
  Manager, as Monitors does: LEMU Resize puts a small GetNextEvent filter
  in the system heap for that, so the menu bar and every window are
  drawn again.
- On a card without `resize=on`, or another card, it does nothing.
- Build: `sh build.sh` (Docker, the Retro68 image). It writes
  `LemuResize.bin`.
