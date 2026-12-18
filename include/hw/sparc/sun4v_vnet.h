/*
 * sun4v-ldom virtual network device ("vnet")
 *
 * A NIC backed by a QEMU network backend (-netdev) that the "sun4v-ldom"
 * machine presents to its guest as a virtual network device: a "network" node
 * under channel-devices in the machine description, served to the Solaris vnet
 * driver over an LDC channel by a virtual switch that lives inside QEMU.
 *
 *   -netdev user,id=n0 -device sun4v-vnet,netdev=n0
 *
 * The virtual switch has a single port: the guest.  It speaks the VIO network
 * protocol (descriptor rings, both directions) with the guest's vnet driver
 * and copies the frames between the rings and the backend.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_VNET_H
#define HW_SPARC_SUN4V_VNET_H

#include "hw/sparc/sun4v_ldc.h"

#define TYPE_SUN4V_VNET "sun4v-vnet"
typedef struct Sun4vVnet Sun4vVnet;
DECLARE_INSTANCE_CHECKER(Sun4vVnet, SUN4V_VNET, TYPE_SUN4V_VNET)

/* cfg-handle value meaning "let the machine pick the next free one" */
#define SUN4V_VNET_AUTO_HANDLE  0xffffffffu

/* the MAC address of the virtual switch (the other end of the channel) */
#define SUN4V_VNET_SWITCH_MAC   0x525400123499ULL

uint32_t sun4v_vnet_cfg_handle(Sun4vVnet *v);
void sun4v_vnet_set_cfg_handle(Sun4vVnet *v, uint32_t handle);

/* the guest's MAC address, as the 48-bit number 0x0000aabbccddeeff */
uint64_t sun4v_vnet_mac(Sun4vVnet *v);

/* MTU of the guest's interface (payload bytes, usually 1500) */
uint32_t sun4v_vnet_mtu(Sun4vVnet *v);

/*
 * Whether the guest should negotiate physical link state updates (VIO 1.5 and
 * later): the "linkprop" bit of the MD network node.
 */
bool sun4v_vnet_linkprop(Sun4vVnet *v);

/* Put the device on LDC channel @ldc_id.  False when the channel is taken. */
bool sun4v_vnet_attach(Sun4vVnet *v, Sun4vHv *hv, uint32_t ldc_id,
                       uint32_t tx_ino, uint32_t rx_ino);

#endif
