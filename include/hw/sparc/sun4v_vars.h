/*
 * Variable store ("NVRAM") of the "sun4v-ldom" machine
 *
 * The OpenBoot variables of a logical domain (boot-device, auto-boot?,
 * reboot-command, ...) do not live in the guest: the logical domain manager
 * keeps them and the guest updates them over the Domain Services
 * "var-config" service.  This is that store.  It lives as long as QEMU does,
 * so it survives the guest's resets, and with a file behind it, QEMU's exits
 * too.  At every reset the variables go to the firmware through the "variables"
 * node of the machine description.
 *
 * File format: one "name=value" per line; backslash, newline and carriage
 * return in a value are written as \\, \n and \r.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_VARS_H
#define HW_SPARC_SUN4V_VARS_H

typedef struct Sun4vVars Sun4vVars;

/* result codes of the var-config protocol (var_config_status_t) */
#define SUN4V_VARS_OK           0
#define SUN4V_VARS_NO_SPACE     1
#define SUN4V_VARS_INVALID_VAR  2
#define SUN4V_VARS_INVALID_VAL  3
#define SUN4V_VARS_NOT_PRESENT  4

/* limits: a name is 1..63 printable characters without '=', a value 1023 */
#define SUN4V_VARS_NAME_MAX     63
#define SUN4V_VARS_VALUE_MAX    1023
#define SUN4V_VARS_TOTAL_MAX    8192    /* bytes of names and values together */

/* A store backed by @file (loaded now, rewritten on every change); NULL: RAM */
Sun4vVars *sun4v_vars_new(const char *file);

/* Set (create or replace) or delete a variable; they return SUN4V_VARS_* */
int sun4v_vars_set(Sun4vVars *v, const char *name, const char *value);
int sun4v_vars_delete(Sun4vVars *v, const char *name);

/*
 * The variables sorted by name, as two arrays of @n strings that belong to the
 * store: valid until the next change.  Free the arrays (not the strings) with
 * g_free().
 */
void sun4v_vars_list(Sun4vVars *v, const char ***names, const char ***values,
                     unsigned int *n);

#endif
