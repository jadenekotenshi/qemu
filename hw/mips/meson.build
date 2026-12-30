mips_ss = ss.source_set()
mips_ss.add(files('bootloader.c', 'mips_int.c'))
common_ss.add(when: 'CONFIG_FW_CFG_MIPS', if_true: files('fw_cfg.c'))
common_ss.add(when: 'CONFIG_LOONGSON3V', if_true: files('loongson3_bootp.c'))
mips_ss.add(when: 'CONFIG_LOONGSON3V', if_true: files('loongson3_virt.c'))
mips_ss.add(when: 'CONFIG_MALTA', if_true: files('malta.c'))
mips_ss.add(when: 'CONFIG_MIPS_CPS', if_true: files('cps.c'))

if 'CONFIG_TCG' in config_all_accel
mips_ss.add(when: 'CONFIG_JAZZ', if_true: files('jazz.c'))
mips_ss.add(when: 'CONFIG_R3KJAZZ', if_true: files('r3kjazz.c'))
mips_ss.add(when: 'CONFIG_SNI_RM200', if_true: files('sni_rm200.c'))
mips_ss.add(when: 'CONFIG_MIPS_RX2030', if_true: files('rx2030.c', 'rx2030_iop.c',
                                                     'rs2030_video.c', 'aic6250.c',
                                                     'nec_v30.c', 'nec_v50.c'))
mips_ss.add(when: 'CONFIG_NEWS_R3K', if_true: files('news_r3k.c'))
mips_ss.add(when: 'CONFIG_NEWS_R4K', if_true: files('news_r4k.c'))
mips_ss.add(when: 'CONFIG_SGI_INDY', if_true: files('sgi_indy.c', 'sgi_mc.c',
                                                   'sgi_hpc3.c', 'sgi_ioc.c',
                                                   'sgi_hostcall.c'))
mips_ss.add(when: 'CONFIG_FULOONG', if_true: files('fuloong2e.c'))
mips_ss.add(when: 'CONFIG_MIPS_BOSTON', if_true: files('boston.c'))
endif

hw_arch += {'mips': mips_ss}
