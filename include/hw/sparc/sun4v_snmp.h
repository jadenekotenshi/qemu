/*
 * A very small SNMP agent for the "snmp" Domain Service
 *
 * On a real logical domain the guest's PICL daemon asks the service
 * processor's SNMP agent for the physical layout of the platform (ENTITY-MIB:
 * entLastChangeTime and the entPhysicalTable) and builds /physical-platform
 * from the answers.  This is that agent, reduced to what PICL needs here: one
 * chassis entity that describes the virtual platform.  It speaks SNMPv1
 * (GetRequest, GetNextRequest) and SNMPv2c (GetBulkRequest), the three
 * requests the guest's libsnmp builds, and answers with a GetResponse.
 *
 * No QEMU dependencies: it is a function from a request packet to a reply
 * packet, so it can be exercised on the host with hand-made BER.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_SNMP_H
#define HW_SPARC_SUN4V_SNMP_H

/* What the chassis entity says about the virtual platform (NUL-terminated) */
typedef struct Sun4vSnmpPlatform {
    const char *descr;          /* entPhysicalDescr */
    const char *name;           /* entPhysicalName */
    const char *firmware;       /* entPhysicalFirmwareRev */
    const char *serial;         /* entPhysicalSerialNum */
    const char *manufacturer;   /* entPhysicalMfgName */
    const char *model;          /* entPhysicalModelName */
} Sun4vSnmpPlatform;

/*
 * Answer the SNMP message @req (@len bytes) into @resp (room for @resp_max
 * bytes).  Returns the length of the reply, or 0 when @req is not a request
 * this agent understands (not BER, an unknown PDU type, too big a reply):
 * the caller then reports the failure the way the Domain Services spec says.
 */
size_t sun4v_snmp_respond(const Sun4vSnmpPlatform *plat,
                          const uint8_t *req, size_t len,
                          uint8_t *resp, size_t resp_max);

#endif
