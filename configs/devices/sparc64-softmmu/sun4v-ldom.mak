# sparc64-softmmu with only the sun4v-ldom machine
#
# Use with: configure --without-default-devices --with-devices-sparc64=sun4v-ldom
#
# Without --without-default-devices the other boards, which are "default y"
# in hw/sparc64/Kconfig, are still built.

CONFIG_SUN4V_LDOM=y
