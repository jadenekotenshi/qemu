/*
 * Domain Services of the "sun4v-ldom" machine
 *
 * The control domain's end of the Domain Services (DS) channel: a reliable
 * LDC channel named by the MD node "domain-services" over which the guest's
 * ds driver registers the services it uses or offers.  What the guest's
 * daemons need from "the rest of the system" comes through here; the first
 * service is "pri", the physical resource inventory, which the fault manager
 * (fmd) cannot start without.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_DS_H
#define HW_SPARC_SUN4V_DS_H

#include "hw/sparc/sun4v_ldc.h"
#include "hw/sparc/sun4v_vars.h"

typedef struct Sun4vDs Sun4vDs;

/* The DS channel on LDC endpoint @ldc_id; NULL when the endpoint is taken. */
Sun4vDs *sun4v_ds_new(Sun4vHv *hv, uint32_t ldc_id, uint32_t tx_ino,
                      uint32_t rx_ino, Sun4vVars *vars);

/*
 * Requests to the guest.  Each returns false when the guest has not registered
 * the service (it is not up yet, or it does not offer it); the answer comes
 * back asynchronously and is only traced.
 */

/* ask the guest to shut down and power off after @delay_ms */
bool sun4v_ds_request_shutdown(Sun4vDs *ds, uint32_t delay_ms);

/* ask the guest to panic (and take a crash dump) */
bool sun4v_ds_request_panic(Sun4vDs *ds);

/* tell the guest that its machine description changed */
bool sun4v_ds_request_md_update(Sun4vDs *ds);

#endif
