# SPDX-License-Identifier: GPL-2.0-or-later

gen = decodetree.process('insns.decode')

m88k_ss = ss.source_set()
m88k_ss.add(gen)
m88k_ss.add(files(
  'cpu.c',
  'disas.c',
  'fpu_helper.c',
  'helper.c',
  'translate.c',
))

m88k_common_system_ss = ss.source_set()
m88k_common_system_ss.add(files('gdbstub.c'))

m88k_system_ss = ss.source_set()
m88k_system_ss.add(files('machine.c'))

target_arch += {'m88k': m88k_ss}
target_system_arch += {'m88k': m88k_system_ss}
target_common_system_arch += {'m88k': m88k_common_system_ss}
