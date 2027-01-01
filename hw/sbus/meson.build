system_ss.add(when: 'CONFIG_SBUS_CARD', if_true: files('sbus_card.c'))
system_ss.add(when: 'CONFIG_SUN_SWIFT', if_true: files('sun_swift.c'))
subdir('sunpc86')
system_ss.add(when: 'CONFIG_SUNPC', if_true: [files('sunpc.c'), sunpc86_dep])
