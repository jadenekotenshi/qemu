#!/usr/bin/env python3
#
# Functional test that stops OpenBIOS at its prompt on sun4m machines and
# checks the SCSI devices and aliases it found, the codec's interrupt
# properties, the nodes of SBus slot 4 and the SPARCserver 600MP's DMA and
# lance buffer nodes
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

    def dma_nodes(self, machine):
        self.boot_to_prompt(machine,
                            '-drive', 'driver=null-co,size=64M,'
                                      'read-zeroes=on,if=none,id=hd',
                            '-device', 'scsi-hd,scsi-id=3,drive=hd')
        return self.forth('show-devs')

    # SunOS 4.1.2 knows the SPARCserver 600MP's SCSI only under a DMA node
    # named "dma" and its lance only under an "lebuffer", the buffer memory
    # QEMU gives that machine. The stock firmware gave it the SPARCstation
    # 10's "espdma" and "ledma", which the SS-10 keeps

    def test_dma_nodes_ss600mp(self):
        devs = self.dma_nodes('SS-600MP')
        self.assertIn('/dma@f,81000/esp@f,80000/sd@3,0 (block)', devs)
        self.assertIn('/lebuffer@f,40000/le@f,60000 (network)', devs)
        self.assertNotIn('espdma', devs)
        self.assertNotIn('ledma', devs)
        aliases = self.forth('dev /aliases .properties device-end')
        self.assertRegex(aliases, r'(?m)^disk +"/iommu/sbus/dma/esp/sd@3,0"$')

    def test_dma_nodes_ss10(self):
        devs = self.dma_nodes('SS-10')
        self.assertIn('/espdma@f,400000/esp@f,800000/sd@3,0 (block)', devs)
        self.assertIn('/ledma@f,400010/le@f,c00000 (network)', devs)
        self.assertNotIn('lebuffer', devs)


if __name__ == '__main__':
    QemuSystemTest.main()
