system_ss.add(files(
  'block.c',
  'cdrom.c',
  'hd-geometry.c'
))
system_ss.add(when: 'CONFIG_FDC', if_true: files('fdc.c'))
system_ss.add(when: 'CONFIG_LISA', if_true: files('lisa_fdc.c', 'lisa_profile.c'))
system_ss.add(when: 'CONFIG_FDC_ISA', if_true: files('fdc-isa.c'))
system_ss.add(when: 'CONFIG_FDC_SYSBUS', if_true: files('fdc-sysbus.c'))
system_ss.add(when: 'CONFIG_XT_HDC', if_true: files('xt-hdc.c'))
system_ss.add(when: 'CONFIG_PFLASH_CFI01', if_true: files('pflash_cfi01.c'))
system_ss.add(when: 'CONFIG_PFLASH_CFI02', if_true: files('pflash_cfi02.c'))
system_ss.add(when: 'CONFIG_SUN4V_VDISK', if_true: files('sun4v_vdisk.c'))
system_ss.add(when: 'CONFIG_SSI_M25P80', if_true: files('m25p80.c'))
system_ss.add(when: 'CONFIG_SSI_M25P80', if_true: files('m25p80_sfdp.c'))
system_ss.add(when: 'CONFIG_SWIM', if_true: files('swim.c', 'swim-track.c'))
system_ss.add(when: 'CONFIG_STRIDE', if_true: files('qic02.c', 'stride_wd.c', 'upd765.c'))
system_ss.add(when: 'CONFIG_NCR_TOWER', if_true: files('tower_wd.c'))
system_ss.add(when: 'CONFIG_WD1772', if_true: files('wd1772.c'))
system_ss.add(when: 'CONFIG_HD63463', if_true: files('hd63463.c'))
system_ss.add(when: 'CONFIG_UPD72065', if_true: files('upd72065.c'))
system_ss.add(when: 'CONFIG_XEN_BUS', if_true: files('xen-block.c'))

system_ss.add(when: 'CONFIG_VIRTIO_BLK', if_true: files('virtio-blk.c'))
system_ss.add(when: 'CONFIG_VIRTIO_BLK', if_true: files('virtio-blk-common.c'))
system_ss.add(when: 'CONFIG_VHOST_USER_BLK', if_true: files('vhost-user-blk.c'))
system_ss.add(when: 'CONFIG_VHOST_USER_BLK', if_true: files('virtio-blk-common.c'))

subdir('dataplane')
system_ss.add(when: 'CONFIG_NEXTCUBE', if_true: files('next-mo.c', 'next-mo-rs.c'))
system_ss.add(when: 'CONFIG_NEXTCUBE', if_true: files('next-fdc.c'))
