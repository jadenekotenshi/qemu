/*
 * Variable store ("NVRAM") of the "sun4v-ldom" machine; see sun4v_vars.h
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/sparc/sun4v_vars.h"

struct Sun4vVars {
    GHashTable *tbl;        /* name -> value, both g_malloc'ed strings */
    char *file;             /* NULL = memory only */
    size_t total;           /* bytes of names and values (with their NULs) */
};

static bool vars_name_ok(const char *name)
{
    size_t n = strlen(name), i;

    if (n < 1 || n > SUN4V_VARS_NAME_MAX) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (name[i] <= ' ' || name[i] > '~' || name[i] == '=') {
            return false;
        }
    }
    return true;
}

static char *vars_escape(const char *s)
{
    GString *out = g_string_new(NULL);

    for (; *s; s++) {
        switch (*s) {
        case '\\':
            g_string_append(out, "\\\\");
            break;
        case '\n':
            g_string_append(out, "\\n");
            break;
        case '\r':
            g_string_append(out, "\\r");
            break;
        default:
            g_string_append_c(out, *s);
        }
    }
    return g_string_free(out, false);
}

static char *vars_unescape(const char *s)
{
    GString *out = g_string_new(NULL);

    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            g_string_append_c(out, *s == 'n' ? '\n' : *s == 'r' ? '\r' : *s);
        } else {
            g_string_append_c(out, *s);
        }
    }
    return g_string_free(out, false);
}

static int vars_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

void sun4v_vars_list(Sun4vVars *v, const char ***names, const char ***values,
                     unsigned int *n)
{
    GList *keys = g_hash_table_get_keys(v->tbl), *k;
    unsigned int count = g_list_length(keys), i = 0;
    const char **sorted = g_new(const char *, count + 1);

    for (k = keys; k; k = k->next) {
        sorted[i++] = k->data;
    }
    g_list_free(keys);
    qsort(sorted, count, sizeof(sorted[0]), vars_cmp);
    *names = sorted;
    *values = g_new(const char *, count + 1);
    for (i = 0; i < count; i++) {
        (*values)[i] = g_hash_table_lookup(v->tbl, sorted[i]);
    }
    *n = count;
}

/* rewrite the file (atomically: a temporary file and a rename) */
static void vars_save(Sun4vVars *v)
{
    GString *out = g_string_new(NULL);
    const char **names, **values;
    unsigned int n, i;
    GError *err = NULL;

    if (!v->file) {
        g_string_free(out, true);
        return;
    }
    sun4v_vars_list(v, &names, &values, &n);
    for (i = 0; i < n; i++) {
        char *e = vars_escape(values[i]);

        g_string_append_printf(out, "%s=%s\n", names[i], e);
        g_free(e);
    }
    g_free(names);
    g_free(values);
    if (!g_file_set_contents(v->file, out->str, out->len, &err)) {
        warn_report("sun4v-ldom: cannot write the variable store '%s': %s",
                    v->file, err->message);
        g_error_free(err);
    }
    g_string_free(out, true);
}

static void vars_load(Sun4vVars *v, const char *file)
{
    char *text, **lines, **l;
    GError *err = NULL;

    if (!g_file_get_contents(file, &text, NULL, &err)) {
        if (!g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            warn_report("sun4v-ldom: cannot read the variable store '%s': %s",
                        file, err->message);
        }
        g_error_free(err);
        return;
    }
    lines = g_strsplit(text, "\n", -1);
    for (l = lines; *l; l++) {
        char *eq = strchr(*l, '=');
        char *value;

        if (!**l) {
            continue;
        }
        if (!eq) {
            warn_report("sun4v-ldom: variable store '%s': line without '=' "
                        "ignored", file);
            continue;
        }
        *eq = 0;
        value = vars_unescape(eq + 1);
        if (sun4v_vars_set(v, *l, value) != SUN4V_VARS_OK) {
            warn_report("sun4v-ldom: variable store '%s': '%s' ignored",
                        file, *l);
        }
        g_free(value);
    }
    g_strfreev(lines);
    g_free(text);
}

Sun4vVars *sun4v_vars_new(const char *file)
{
    Sun4vVars *v = g_new0(Sun4vVars, 1);

    v->tbl = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (file) {
        /* load first: every set() would rewrite the file half way through */
        vars_load(v, file);
        v->file = g_strdup(file);
    }
    return v;
}

int sun4v_vars_set(Sun4vVars *v, const char *name, const char *value)
{
    const char *old;
    size_t oldlen = 0, newlen;

    if (!vars_name_ok(name)) {
        return SUN4V_VARS_INVALID_VAR;
    }
    if (strlen(value) > SUN4V_VARS_VALUE_MAX) {
        return SUN4V_VARS_INVALID_VAL;
    }
    old = g_hash_table_lookup(v->tbl, name);
    if (old) {
        oldlen = strlen(name) + strlen(old) + 2;
    }
    newlen = strlen(name) + strlen(value) + 2;
    if (v->total - oldlen + newlen > SUN4V_VARS_TOTAL_MAX) {
        return SUN4V_VARS_NO_SPACE;
    }
    v->total = v->total - oldlen + newlen;
    g_hash_table_replace(v->tbl, g_strdup(name), g_strdup(value));
    vars_save(v);
    return SUN4V_VARS_OK;
}

int sun4v_vars_delete(Sun4vVars *v, const char *name)
{
    const char *old = g_hash_table_lookup(v->tbl, name);

    if (!old) {
        return SUN4V_VARS_NOT_PRESENT;
    }
    v->total -= strlen(name) + strlen(old) + 2;
    g_hash_table_remove(v->tbl, name);
    vars_save(v);
    return SUN4V_VARS_OK;
}
