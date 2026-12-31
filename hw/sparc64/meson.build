sparc64_ss = ss.source_set()
sparc64_ss.add(files('sparc64.c', 'sun_obp_nvram.c'))
sparc64_ss.add(when: 'CONFIG_NIAGARA', if_true: files('niagara.c'))
sparc64_ss.add(when: 'CONFIG_SUN4V_LDOM', if_true: files('sun4v_ldom.c', 'sun4v_ldom_md.c',
                                                                 'sun4v_md.c', 'sun4v_hv.c',
                                                                 'sun4v_ldc.c', 'sun4v_vds.c',
                                                                 'sun4v_vnet.c',
                                                                 'sun4v_ds.c', 'sun4v_vars.c',
                                                                 'sun4v_snmp.c', 'sun4v_null.c'))
sparc64_ss.add(when: 'CONFIG_ULTRA2', if_true: files('ultra2.c', 'sun4u_sysio.c'))
sparc64_ss.add(when: 'CONFIG_ULTRA80', if_true: files('ultra80.c'))
sparc64_ss.add(when: 'CONFIG_SUN4U_IOMMU', if_true: files('sun4u_iommu.c'))
sparc64_ss.add(when: 'CONFIG_SUN4U', if_true: files('sun4u.c'))

hw_arch += {'sparc64': sparc64_ss}
