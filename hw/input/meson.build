system_ss.add(files('hid.c'))
system_ss.add(when: 'CONFIG_ADB', if_true: files('adb.c', 'adb-mouse.c', 'adb-kbd.c'))
system_ss.add(when: 'CONFIG_PCKBD', if_true: files('pckbd.c'))
system_ss.add(when: 'CONFIG_LISA', if_true: files('lisa_cops.c'))
system_ss.add(when: 'CONFIG_PL050', if_true: files('pl050.c'))
system_ss.add(when: 'CONFIG_PS2', if_true: files('ps2.c'))
system_ss.add(when: 'CONFIG_STELLARIS_GAMEPAD', if_true: files('stellaris_gamepad.c'))

system_ss.add(when: 'CONFIG_VIRTIO_INPUT', if_true: files('virtio-input.c'))
system_ss.add(when: 'CONFIG_VIRTIO_INPUT', if_true: files('virtio-input-hid.c'))
system_ss.add(when: 'CONFIG_VIRTIO_INPUT_HOST', if_true: files('virtio-input-host.c'))

system_ss.add(when: 'CONFIG_LASIPS2', if_true: files('lasips2.c'))

system_ss.add(when: 'CONFIG_VMMOUSE_MMIO', if_true: files('vmmouse-mmio.c'))
system_ss.add(when: 'CONFIG_NEXTCUBE', if_true: files('next-kms.c'))
system_ss.add(when: 'CONFIG_NEWS_HID', if_true: files('news_hid.c'))
