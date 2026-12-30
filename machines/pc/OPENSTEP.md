# OPENSTEP 4.2 (Intel) on the PC

**TL;DR** OPENSTEP's PS/2 mouse driver needs two switches that are off by
default, so no other guest changes:
`-global i8042.mouse-throttle=on -global isa-i8259.cascade-drop=on`.

    qemu-system-i386 -M pc -cpu pentium2 -m 512 -vga std \
        -global i8042.mouse-throttle=on -global isa-i8259.cascade-drop=on \
        -drive if=ide,media=disk,file=openstep.img,format=raw \
        -drive if=ide,media=cdrom,file=OpenStep-Install-4.2.iso

(`openstep.img` and the ISO are yours; they are not part of LEMU.)

[os42/run.sh](os42/run.sh) and [ns33/run.sh](ns33/run.sh) start OPENSTEP 4.2
and NeXTSTEP 3.3 with these switches and with network and sound cards they have
drivers for. Their README.txt files say how to install from your own CD.

## The mouse jumps to the top and clicks by itself

- **Cause.** The i8042 made the next mouse byte, and IRQ12, available the
  instant the guest read the previous one. A real mouse needs about a
  millisecond a byte on its serial line. OPENSTEP's `PS2Mouse` handler is not
  re-entrant and enables interrupts, so a back-to-back IRQ12 lands in the
  middle of the previous one and corrupts its byte counter. Every packet is
  then read a byte late: the pointer goes to the top of the screen, buttons
  press by themselves and vertical moves turn horizontal.
- **Fix.** `-global i8042.mouse-throttle=on` paces the mouse bytes 1 ms apart
  with the same timer `kbd-throttle` uses for the keyboard.

## The mouse and keyboard stop for good

- **Cause.** The master's IRQ2 input is the slave's INT output. When the
  slave stops asserting it before the CPU has acknowledged (the guest masked
  its only pending interrupt), the master kept the edge-latched request, and
  the CPU took a spurious IRQ15. OPENSTEP sends no EOI to the master for it,
  so the cascade stays in service and no slave interrupt (the PS/2 mouse on
  IRQ12) arrives again.
- **Fix.** `-global isa-i8259.cascade-drop=on` makes the master forget the
  latched IRQ2 when the slave withdraws it. A real 8259A keeps it, which is
  why it is off by default.
- Bursts of relative mouse events show it: six of them used to leave the
  master with `isr=04`; with the switch the PIC is idle after each.

## Boot

OPENSTEP 4.2 boots to the login window from an IDE disk with `-cpu pentium2`
and `-vga std`. The kernel finds the IDE disk and the ATAPI CD-ROM, and
`PS2Controller` and `PCKeyboard0` attach.
