m68k_ss = ss.source_set()
m68k_ss.add(when: 'CONFIG_AN5206', if_true: files('an5206.c', 'mcf5206.c'))
m68k_ss.add(when: 'CONFIG_MCF5208', if_true: files('mcf5208.c', 'mcf_intc.c'))
m68k_ss.add(when: 'CONFIG_NEXTCUBE', if_true: files('next-cube.c', 'next-scsi.c', 'next-tmc.c', 'next-ncc.c',
                                                    'next-nbic.c'))
m68k_ss.add(when: 'CONFIG_LISA', if_true: files('lisa.c'))
m68k_ss.add(when: 'CONFIG_STRIDE', if_true: files('stride.c'))
m68k_ss.add(when: 'CONFIG_NCR_TOWER', if_true: files('ncr_tower.c'))
m68k_ss.add(when: 'CONFIG_NCR_TOWER32', if_true: files('ncr_tower32.c'))
m68k_ss.add(when: 'CONFIG_Q800', if_true: files('q800.c', 'q800-glue.c'))
m68k_ss.add(when: 'CONFIG_MACII', if_true: files('macii.c', 'macii-scsi.c'))
m68k_ss.add(when: 'CONFIG_NEWS_68K', if_true: files('news_68k.c'))
m68k_ss.add(when: 'CONFIG_HP300', if_true: files('hp300.c', 'hp300-hi.c', 'upi41.c', 'hp98644.c', 'hp98620.c', 'hp98265a.c', 'hp98643.c', 'hp300-topcat.c', 'hp300-catseye.c'))
m68k_ss.add(when: 'CONFIG_ATARI_TT', if_true: files('atari-tt.c', 'atari-ikbd.c', 'atari-ttvideo.c', 'atari-linea.c', 'atari-rtc.c', 'atari-fdc.c', 'atari-scsi.c', 'atari-riebl.c', 'atari-hostfs.c'))
m68k_ss.add(when: 'CONFIG_ATARI_MFP', if_true: files('atari-mfp.c'))
m68k_ss.add(when: 'CONFIG_LUNA68K', if_true: files('luna68k.c', 'luna68k-ioc.c', 'luna68k-gpu.c', 'luna68k-cmc.c'))
m68k_ss.add(when: 'CONFIG_M68K_VIRT', if_true: files('virt.c'))

hw_arch += {'m68k': m68k_ss}
