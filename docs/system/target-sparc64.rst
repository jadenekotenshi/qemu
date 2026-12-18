.. _Sparc64-System-emulator:

Sparc64 System emulator
-----------------------

Use the executable ``qemu-system-sparc64`` to simulate a Sun4u
(UltraSPARC PC-like machine), Sun4v (T1 PC-like machine), generic
Niagara (T1) machine, or a Sun4v logical domain (``sun4v-ldom``, a
virtual machine that needs no Sun firmware). The Sun4u emulator is mostly
complete, being able to run Linux, NetBSD and OpenBSD in headless
(-nographic) mode. The Sun4v emulator is still a work in progress.

The Niagara T1 emulator makes use of firmware and OS binaries supplied
in the S10image/ directory of the OpenSPARC T1 project
http://download.oracle.com/technetwork/systems/opensparc/OpenSPARCT1_Arch.1.5.tar.bz2
and is able to boot the disk.s10hw2 Solaris image.

::

   qemu-system-sparc64 -M niagara -L /path-to/S10image/ \
                       -nographic -m 256 \
                       -drive if=pflash,readonly=on,file=/S10image/disk.s10hw2

The Sun4u machine emulates the following peripherals:

-  UltraSparc IIi APB PCI Bridge

-  PCI VGA compatible card with VESA Bochs Extensions

-  PS/2 mouse and keyboard

-  Non Volatile RAM M48T59

-  PC-compatible serial ports

-  2 PCI IDE interfaces with hard disk and CD-ROM support

-  Floppy disk

Sun4v logical domain machine
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The ``sun4v-ldom`` machine is a virtual sun4v logical domain: QEMU implements
the sun4v hypervisor API itself and serves virtual disks, network interfaces
and the domain services over logical domain channels, so no Sun firmware is
needed.  The firmware is the ``sun4v`` port of OpenBIOS, passed with ``-bios``.
It has only virtual devices, so there is no PCI bus, no USB and no graphics;
the guest's console is the first serial port.  It runs Solaris 10.

::

   qemu-system-sparc64 -M sun4v-ldom -bios openbios-sun4v.bin -m 1024 -smp 4 \
       -drive file=disk.qcow2,format=qcow2,if=none,id=vd0 \
       -device sun4v-vdisk,drive=vd0 \
       -netdev user,id=n0 -device sun4v-vnet,netdev=n0

The machine takes the following options (``-M sun4v-ldom,NAME=VALUE``):

.. list-table::
   :header-rows: 1
   :widths: 20 12 68

   * - Option
     - Default
     - Meaning
   * - ``nvram``
     - none
     - File that keeps the OpenBoot variables across QEMU runs.
   * - ``domaining``
     - ``on``
     - Logical-domain mode of the guest kernel: ``on``, ``supported`` or
       ``off``.
   * - ``ra-base``
     - ``0``
     - Real address of the start of the partition RAM.
   * - ``ldc-mapin``
     - ``on``
     - Let the guest map memory exported by a peer with ``ldc_mapin``.
   * - ``watchdog``
     - ``on``
     - Offer the hypervisor watchdog to the guest.
   * - ``heartbeat-ms``
     - ``500``
     - Period of the timer that keeps the main loop from sleeping forever when
       a wakeup is lost; ``0`` turns it off.
   * - ``hv-debug``
     - ``off``
     - Enable the test-only hypervisor calls.
   * - ``ldc-debug``
     - ``off``
     - Trace the LDC channels and the virtual disk servers on stderr.

Virtual devices are added with ``-device``:

-  ``sun4v-vdisk``: a virtual disk (``drive=``; ``cdrom=on`` for a CD or DVD;
   ``cfg-handle=``).  At most 16.

-  ``sun4v-vnet``: a virtual network interface (``netdev=``, ``mac=``,
   ``cfg-handle=``, ``mtu=``, ``proto-minor=``).  At most 4.

The CPU is ``Sun-UltraSparc-T1`` by default and ``-smp`` accepts up to 64
CPUs.  See :ref:`sun4v-ldom` for the complete description (devices, OpenBoot
variables, power control, guest support, limitations and use with libvirt) and
:ref:`sun4v-ldom-internals` for the design notes.

.. toctree::
   :maxdepth: 1

   sparc/sun4v-ldom
