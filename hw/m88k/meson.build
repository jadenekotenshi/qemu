# SPDX-License-Identifier: GPL-2.0-or-later

m88k_ss = ss.source_set()
m88k_ss.add(when: 'CONFIG_MC88200', if_true: files('mc88200.c'))

hw_arch += {'m88k': m88k_ss}
