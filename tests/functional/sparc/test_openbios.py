#!/usr/bin/env python3
#
# Functional test that stops OpenBIOS at its prompt on sun4m machines and
# checks the SCSI devices and aliases it found, the codec's interrupt
# properties and the nodes of SBus slot 4
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import QemuSystemTest
from qemu_test import exec_command_and_wait_for_pattern
from qemu_test import wait_for_console_pattern


class OpenBIOSSun4m(QemuSystemTest):

    timeout = 60

    def boot_to_prompt(self, machine, *args):
        self.set_machine(machine)
        self.vm.set_console()
        self.vm.add_args('-prom-env', 'auto-boot?=false',
                         '-prom-env', 'input-device=ttya',
                         '-prom-env', 'output-device=ttya',
                         *args)
        self.vm.launch()
        wait_for_console_pattern(self, "Type 'help' for detailed information")
        wait_for_console_pattern(self, '0 > ')

    def forth(self, cmd):
        # OpenBIOS ends the output of each line with " ok"
        out = exec_command_and_wait_for_pattern(self, cmd, ' ok')
        return out.decode(errors='replace').replace('\r', '')

    def test_empty_scsi_targets(self):
        # A disk on target 3, where the SPARCstation 5 has it, and nothing
        # on the other targets. The stock firmware took every empty target
        # for a device of unknown type, and the disk got only disk3, so
        # the default boot-device "disk:a disk" found no disk
        self.boot_to_prompt('SS-5',
                            '-drive', 'driver=null-co,size=64M,'
                                      'read-zeroes=on,if=none,id=hd',
                            '-device', 'scsi-hd,scsi-id=3,drive=hd')
        devs = self.forth('show-devs')
        self.assertIn('/esp@5,8800000/sd@3,0 (block)', devs)
        for target in (0, 1, 2, 4, 5, 6, 7):
            self.assertNotIn(f'/sd@{target},0 ', devs)
        aliases = self.forth('dev /aliases .properties device-end')
        self.assertNotIn('UNKNOWN', aliases)
        self.assertRegex(aliases, r'(?m)^disk +"[^"]*/sd@3,0"$')

    def test_cs4231_intr(self):
        # The SS-5's codec is at SBus level 5 ("interrupts" 5), which is
        # processor level 9 on sun4m: "intr" must say 0x39, an SBus
        # interrupt at level 9, as on the real machine's PROM. SunOS 4 and
        # Linux take "intr", Solaris "interrupts"
        self.boot_to_prompt('SS-5')
        props = self.forth('dev /iommu/sbus/SUNW,CS4231 .properties '
                           'device-end')
        self.assertRegex(props, r'(?m)^interrupts +5 *$')
        self.assertRegex(props, r'(?m)^intr +-- 8 : 00 00 00 39 00 00 00 00')

    def slot4_nodes(self, machine):
        self.boot_to_prompt(machine)
        devs = self.forth('show-devs')
        return ('/SUNW,CS4231@4,c000000' in devs,
                '/power-management@4,a000000' in devs)

    # SBus slot 4 has the codec and the APC on the SS-5 and the SS-4, the
    # APC alone on the SPARCClassic and nothing on the LX. The stock
    # firmware gave every one of them both nodes; Linux and NetBSD then
    # took a chip that is not there

    def test_slot4_ss5(self):
        self.assertEqual(self.slot4_nodes('SS-5'), (True, True))

    def test_slot4_ss4(self):
        self.assertEqual(self.slot4_nodes('SS-4'), (True, True))

    def test_slot4_classic(self):
        self.assertEqual(self.slot4_nodes('SPARCClassic'), (False, True))

    def test_slot4_lx(self):
        self.assertEqual(self.slot4_nodes('LX'), (False, False))

    def test_slot4_voyager(self):
        self.assertEqual(self.slot4_nodes('Voyager'), (False, False))


if __name__ == '__main__':
    QemuSystemTest.main()
