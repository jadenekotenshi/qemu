.. _sun4v-ldom:

Sun4v Logical Domain (``sun4v-ldom``)
=====================================

The ``sun4v-ldom`` machine of ``qemu-system-sparc64`` is a virtual
sun4v (UltraSPARC T1) platform that looks, to its guest, like a *logical
domain* of a real sun4v server: a handful of CPUs, some RAM, a hypervisor
console and virtual devices reached through Logical Domain Channels (LDC).
It has only virtual devices, so there is no PCI bus, no USB and no graphics.

It is a different machine from ``niagara``.  ``niagara`` models a whole
Sun Fire T2000 and runs Sun's own hypervisor and OpenBoot images.
``sun4v-ldom`` needs no Sun firmware at all:

* QEMU implements the sun4v hypervisor API itself.  The guest executes
  ``ta`` instructions (hypercalls) and QEMU answers them; there is no
  hypervisor binary and the CPU never enters hyperprivileged mode.
* The firmware is a port of OpenBIOS (architecture ``sun4v``) that is loaded
  at the start of the guest's RAM, the way a hypervisor enters a guest.
* Disks, network interfaces and the Domain Services control channel are
  served to the guest by code inside QEMU, over LDC, using the same
  protocols the Solaris ``vdc``, ``vnet`` and ``ds`` drivers speak to a real
  control/service domain.

Solaris 10 (1/13, "U11") installs onto a virtual disk and boots to a login
prompt on it, including with a ZFS root and with many virtual CPUs.  See
`Guest support`_ for what was tried.

Requirements
------------

* ``qemu-system-sparc64``, with a CPU that has the sun4v hypervisor feature.
  The default CPU is ``Sun-UltraSparc-T1``; the machine refuses CPUs
  without a hypervisor.  The CPU model sets the ``hwcap-list`` that the
  guest sees: ``vis`` for ``Sun-UltraSparc-T1``, ``popc vis vis2`` for
  ``-cpu Sun-UltraSparc-T2``.  Solaris 11.4 needs the T2: some of its
  programs (``gdb``) and code that GCC builds need VIS 2.
* The firmware image, a flat binary built from the sun4v port of OpenBIOS
  (see ``Documentation/sun4v-ldom.txt`` in the OpenBIOS sources).  Pass it
  with ``-bios``; without ``-bios`` QEMU looks for a file named
  ``openbios-sun4v`` in its firmware search path.
* A guest operating system.  Solaris media and images are not part of QEMU
  and must be obtained under their own licence.

Quick start
-----------

Boot an installed Solaris 10 disk::

   qemu-system-sparc64 -M sun4v-ldom -bios openbios-sun4v.bin \
       -m 1024 -smp 4 \
       -drive file=disk.qcow2,format=qcow2,if=none,id=vd0 \
       -device sun4v-vdisk,drive=vd0 \
       -netdev user,id=n0 -device sun4v-vnet,netdev=n0

Boot an installation DVD and install onto a virtual disk::

   qemu-system-sparc64 -M sun4v-ldom -bios openbios-sun4v.bin \
       -m 2048 -smp 4 \
       -drive file=disk.qcow2,format=qcow2,if=none,id=vd0 \
       -device sun4v-vdisk,drive=vd0 \
       -drive file=install.iso,format=raw,if=none,readonly=on,id=cd0 \
       -device sun4v-vdisk,drive=cd0,cdrom=on \
       -netdev user,id=n0 -device sun4v-vnet,netdev=n0

The console is the hypervisor console of the domain, connected to the first
serial port.  Without ``-nographic`` or ``-serial`` QEMU opens its window, which
starts on the monitor; the guest's console is the ``serial0`` view (*View*,
then *serial0*, or Ctrl+Alt+2), and *View*, then *Show Tabs*, adds tabs for the
monitor and the console.  With ``-nographic`` the console is the terminal.  There
is no keyboard device and no framebuffer: the serial console is the only way
to interact with the guest.  Boot takes roughly one to one and a half minutes
for Solaris 10 on a current PC (TCG).

A BREAK on the serial backend (``Ctrl-A b`` with ``-nographic``) reaches the
guest as the hypervisor's virtual BREAK.

The firmware's defaults are ``auto-boot?`` true and ``boot-device`` ``disk``.
When the disk has nothing to boot, as with a new empty disk, the firmware
stops at its ``0 >`` prompt, where an installation DVD is started with
``boot cdrom``.  Firmware device aliases come from the machine description: ``disk`` is
the first virtual hard disk, ``cdrom`` the first CD/DVD, ``net`` the first
virtual network device, and further devices are named ``disk<n>``,
``cdrom<n>`` and ``net<n>`` after their ``cfg-handle``.  ``virtual-console``
is the console.

Machine options
---------------

The machine has the following properties, given as ``-M sun4v-ldom,NAME=VALUE``.

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Property
     - Default
     - Meaning
   * - ``nvram``
     - none
     - File that keeps the OpenBoot variables (``boot-device``,
       ``auto-boot?``, ...) across QEMU runs.  Without it they live as long
       as the QEMU process.  See `OpenBoot variables`_.
   * - ``domaining``
     - ``on``
     - Logical-domain mode of the guest kernel.  ``on`` publishes
       ``domaining-enabled 1``: the Solaris kernel takes over the firmware
       client interface and registers the ``var-config`` Domain Service, so
       ``eeprom(1)`` works.  ``supported`` publishes ``0`` (the kernel only
       loads the DR and FMA service modules).  ``off`` leaves the property
       out and the kernel keeps using the firmware throughout.
   * - ``ra-base``
     - ``0``
     - Real address of the start of the partition RAM.
   * - ``ldc-mapin``
     - ``on``
     - Allow the guest to map memory exported by a peer (the virtual
       switch's descriptor ring) with ``ldc_mapin``.  With ``off`` the call
       answers ``ENOTSUPPORTED`` and the guest copies with ``ldc_copy``
       instead.
   * - ``watchdog``
     - ``on``
     - Offer the hypervisor watchdog (``mach_set_watchdog``).  The Solaris
       kernel then arms it and pats it; if it stops patting for the timeout
       (10 s) the action of ``-action watchdog=`` is taken (reset by
       default).  ``off`` leaves the platform properties out and the
       kernel runs without a watchdog.
   * - ``heartbeat-ms``
     - ``500``
     - Period of a timer that keeps the main loop from sleeping forever when
       a wakeup is lost (seen with io_uring on one WSL2 kernel).  ``0``
       turns it off.
   * - ``hv-debug``
     - ``off``
     - Enable the test-only hypervisor calls (not part of the hypervisor API).
   * - ``ldc-debug``
     - ``off``
     - Trace the LDC channels and the virtual disk servers on stderr.

``-m`` sets the size of the partition RAM and ``-smp`` the number of virtual
CPUs, up to 64.  Only the boot CPU runs at power on; the firmware starts the
others (``cpu_start``) before it hands over to the guest.

CPUs run in a *guest-only* mode: the hypervisor registers of a real CPU do
not exist and the guest cannot tell.  ``%tick`` and ``%stick`` run at 100 MHz
and that is also the clock frequency the guest reports (``psrinfo`` shows
``100 MHz``); the figure is informational and does not limit speed.

Virtual devices
---------------

``sun4v-vdisk``
~~~~~~~~~~~~~~~

A block backend presented to the guest as a virtual disk, served to the
Solaris ``vdc`` driver over an LDC channel (VIO version 1.1, descriptor ring
mode)::

   -drive file=disk.img,if=none,id=vd0 -device sun4v-vdisk,drive=vd0

Properties:

``drive``
    The block backend (required).  The usual block device properties
    (``logical_block_size`` and so on) are accepted.
``cdrom``
    ``on`` presents the disk as a CD/DVD: read-only, 2048-byte blocks, a
    single-slice label.  Default ``off``.
``cfg-handle``
    The guest's name for the disk (the ``cfg-handle`` of its machine
    description node).  By default the machine picks the next free number in
    the order of the devices' QOM paths.

At most 16 virtual disks are accepted; further ones are ignored with a warning.

The image carries its own disk label, as images exported by a real virtual
disk server do: an SMI label (VTOC) or an EFI label.  An image without a
label shows the default geometry and a VTOC with only the "backup" slice.
The device id Solaris uses for the disk is kept in the image, in the block
Solaris itself uses, and is made up on first use.  Read-only media cannot
hold one.

``sun4v-vnet``
~~~~~~~~~~~~~~

A network interface backed by a QEMU network backend, served to the Solaris
``vnet`` driver over an LDC channel by a virtual switch inside QEMU::

   -netdev user,id=n0 -device sun4v-vnet,netdev=n0

Properties: ``netdev`` and ``mac`` (the usual NIC properties), ``cfg-handle``
(as for disks), ``mtu`` (default 1500) and ``proto-minor`` (the VIO minor
version offered, default 6).

The switch has one port, the guest.  Up to four virtual network devices are
accepted.  A guest configured for two interfaces (``vnet0`` and ``vnet1``)
needs two ``sun4v-vnet`` devices; with fewer, the missing interface fails to
plumb at boot.

OpenBoot variables
------------------

The OpenBoot variables of a logical domain do not live in the guest: the
logical domain manager keeps them and the guest changes them over the
``var-config`` Domain Service.  The machine plays the manager.

* Variables set at the firmware prompt (``setenv``, ``set-default``) and
  with ``eeprom(1)`` in the guest go to the machine's variable store.
* The store is passed to the firmware through the machine description at
  every reset, so it survives guest resets and reboots.
* With ``-M sun4v-ldom,nvram=FILE`` the store is also written to ``FILE``
  (atomically, on every change) and read back at the next start.  The format
  is one ``name=value`` per line, with ``\\``, ``\n`` and ``\r`` escaped in
  values.  A name is 1 to 63 printable characters without ``=``; a value is
  up to 1023 characters; names and values together may not exceed 8192 bytes.

Power and reset
---------------

``system_powerdown``
    Asks the guest to shut down and power off through the ``domain-shutdown``
    Domain Service, as the logical domain manager does.  It works once the
    guest has registered the service (Solaris does at boot); before that QEMU
    prints a warning and ignores the request.  With a hypervisor-aware
    management stack such as libvirt, the same request is what "shut down"
    and "reboot" use.
``inject-nmi``
    Asks the guest to panic (and dump) through the ``domain-panic`` service.
``system_reset``
    Resets the machine: the CPUs, the hypervisor state, the machine
    description and the firmware image are all rebuilt, and the guest boots
    again.  The virtual disks and the variable store are untouched.
Guest poweroff
    ``mach_exit`` (what ``poweroff`` ends in) requests a QEMU shutdown.
Guest reboot
    ``mach_sir`` (what ``reboot`` ends in) requests a QEMU system reset.

Live migration and saving VM state are not supported.

Guest support
-------------

Tried so far (boots are TCG, single process, default multi-threaded TCG):

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - Guest
     - State
   * - Solaris 10 1/13 (U11)
     - Installs onto a virtual disk and boots to a login prompt, with UFS
       and with ZFS root.  Tried with 1, 2, 4, 8, 16 and 32 virtual CPUs
       and RAM from 1 to 4 GB.  FTP transfers through ``sun4v-vnet`` are
       part of the regression checks.
   * - Solaris 10 11/06
     - The installation DVD boots to the installer's first menu.  It needs
       about 2.5 minutes on a current PC to get there.
   * - Solaris 11.4
     - Installs from the 11.4.42 text installer onto a virtual disk (ZFS
       root on a slice) and boots to a login prompt, and ``pkg update``
       takes it to SRU 90 (11.4.90); tried with 4 virtual CPUs and 4 GB
       RAM.  Use ``-cpu Sun-UltraSparc-T2`` (see Requirements).  The
       installer's root file system is in RAM, and its last step runs out
       of memory with 4 GB: before the install, add a swap volume on an
       extra virtual disk from the installer's shell (``zpool create``,
       ``zfs create -V``, ``swap -a``).  With more than 4 GB RAM the boot
       loader stops with an unhandled trap.
   * - Other guests
     - Not tried.

Known limitations
-----------------

* There is only one logical domain.  The only LDC peers are the ones QEMU
  provides: the virtual disk servers, the virtual switch, the Domain Services
  and the SNMP agent behind the ``snmp`` service (a minimal ENTITY-MIB
  agent, enough for the guest's PICL plug-in).
* The global demap API group is offered only when the domain has one CPU.
* ``ldc_revoke`` is not supported (as on the real hypervisor).
* Hardware not found in a logical domain does not exist: no PCI, no
  USB, no graphics, no hardware watchdog beyond the hypervisor's.
* The reported CPU clock is 100 MHz regardless of host speed.

Using the machine with libvirt
------------------------------

libvirt does not know the machine.  It treats every ``sparc64`` machine like
``sun4u``: it assumes a PCI bus named ``pci`` and gives every device it
generates a PCI address, so the standard device elements have to be adapted
with ``<qemu:override>``.  The following domain was tested with libvirt
12.0.0 (``qemu:///session``) and Solaris 10 1/13: boot, ``virsh shutdown``,
``virsh reboot`` and ``virsh reset`` all work, including with two network
interfaces.

.. code-block:: xml

   <domain type='qemu' xmlns:qemu='http://libvirt.org/schemas/domain/qemu/1.0'>
     <name>sun4v</name>
     <memory unit='MiB'>1024</memory>
     <vcpu>4</vcpu>
     <os>
       <type arch='sparc64' machine='sun4v-ldom'>hvm</type>
       <loader readonly='yes' type='rom'>/path/to/openbios-sun4v.bin</loader>
       <boot dev='hd'/>
     </os>
     <devices>
       <emulator>/path/to/qemu-system-sparc64</emulator>
       <controller type='usb' model='none'/>
       <memballoon model='none'/>
       <disk type='file' device='disk'>
         <driver name='qemu' type='qcow2'/>
         <source file='/path/to/disk.qcow2'/>
         <target dev='vda' bus='virtio'/>
       </disk>
       <interface type='user'>
         <mac address='52:54:00:12:34:57'/>
         <model type='sun4v-vnet'/>
       </interface>
       <serial type='pty'><target port='0'/></serial>
       <console type='pty'><target type='serial' port='0'/></console>
     </devices>
     <qemu:override>
       <qemu:device alias='virtio-disk0'>
         <qemu:frontend>
           <qemu:property name='driver' type='string' value='sun4v-vdisk'/>
           <qemu:property name='bus' type='remove'/>
           <qemu:property name='addr' type='remove'/>
           <qemu:property name='bootindex' type='remove'/>
         </qemu:frontend>
       </qemu:device>
       <qemu:device alias='net0'>
         <qemu:frontend>
           <qemu:property name='bus' type='remove'/>
           <qemu:property name='addr' type='remove'/>
         </qemu:frontend>
       </qemu:device>
     </qemu:override>
   </domain>

The disk is declared as a ``virtio`` disk so that libvirt generates and
manages its block device, and the override turns the generated
``virtio-blk-pci`` device into ``sun4v-vdisk``.  Each further network
interface needs an override with the alias ``net1``, ``net2``, and so on.

A CD or DVD image cannot use the same trick: libvirt refuses a ``cdrom``
device on the ``virtio`` bus ("does not support ejectable media").  It is
declared on the ``scsi`` bus instead.  libvirt then generates two devices: an
``lsi`` SCSI controller (alias ``scsi0``) on the PCI bus the machine does not
have, and a ``scsi-cd`` device (alias ``scsi0-0-<unit>``) for the image.  The
overrides turn the controller into ``sun4v-null``, a device with no bus that
does nothing and that the guest never sees, and the CD into a ``sun4v-vdisk``
with ``cdrom=on``:

.. code-block:: xml

   <disk type='file' device='cdrom'>
     <driver name='qemu' type='raw'/>
     <source file='/path/to/disk.iso'/>
     <target dev='sdc' bus='scsi'/>
     <readonly/>
   </disk>

and, inside ``<qemu:override>``:

.. code-block:: xml

   <qemu:device alias='scsi0'>
     <qemu:frontend>
       <qemu:property name='driver' type='string' value='sun4v-null'/>
       <qemu:property name='bus' type='remove'/>
       <qemu:property name='addr' type='remove'/>
     </qemu:frontend>
   </qemu:device>
   <qemu:device alias='scsi0-0-2'>
     <qemu:frontend>
       <qemu:property name='driver' type='string' value='sun4v-vdisk'/>
       <qemu:property name='bus' type='remove'/>
       <qemu:property name='scsi-id' type='remove'/>
       <qemu:property name='device_id' type='remove'/>
       <qemu:property name='cdrom' type='bool' value='true'/>
     </qemu:frontend>
   </qemu:device>

The alias of the CD follows its SCSI unit: libvirt assigns the address from
the target name (``sdc`` is unit 2).  Check the generated alias with
``virsh dumpxml`` (``<alias name='scsi0-0-2'/>``) and use the same name in the
override.  Further CDs share the ``scsi0`` controller and need an override
each.

The CD is fixed for the life of the QEMU process: ``sun4v-vdisk`` has no tray,
so ``virsh change-media`` cannot eject or swap the image of a running domain.
Change the ``<source>`` while the domain is shut off instead.

``virsh shutdown`` is answered through the ``domain-shutdown`` Domain
Service.  ``virsh reboot`` is libvirt's "fake reboot": it sends the same
request, and when QEMU reports that the guest has shut down, resets the
machine and restarts the CPUs.  This relies on libvirt's ``-no-shutdown``.

The BIOS (OpenBoot) variables are the only thing that needs a command line
switch.  QEMU merges a second ``-machine`` option into the one libvirt
generates, so the variable store is given as:

.. code-block:: xml

   <qemu:commandline>
     <qemu:arg value='-machine'/>
     <qemu:arg value='sun4v-ldom,nvram=/path/to/domain.vars'/>
   </qemu:commandline>

The file is created when a variable is first set.  It can also be written in
advance, for example with ``boot-device=cdrom`` to boot an installation DVD.
libvirt does not manage this file: it is not created, relabelled or removed
with the domain, so it must be writable by the user QEMU runs as.

Debugging
---------

``-M sun4v-ldom,ldc-debug=on`` traces the LDC channels and the disk servers on
stderr.  ``-M sun4v-ldom,hv-debug=on`` enables the test-only hypercalls (see
:ref:`sun4v-ldom-internals`).
