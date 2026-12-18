/*
 * sun4v machine description (MD) binary writer
 *
 * Nodes and properties are kept in creation order; md_builder_finish()
 * lays out the node block, the (deduplicated) name block and the data block
 * in the order the reference mdgen tool does, so the result is accepted by
 * every consumer of the format (Solaris md_init_intern(), the firmware).
 * The element layout was cross-checked against the guest MD of a real LDom
 * (see reference-s7-ldom/mddump.py in the project notes) and against the
 * writer used for the Niagara/T2000 machine.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/sparc/sun4v_md.h"

#define MD_TAG_NODE         'N'
#define MD_TAG_NODE_END     'E'
#define MD_TAG_PROP_ARC     'a'
#define MD_TAG_PROP_VAL     'v'
#define MD_TAG_PROP_STR     's'
#define MD_TAG_PROP_DATA    'd'
#define MD_TAG_LIST_END     0x00

#define MD_TRANSPORT_VERSION    0x10000
#define MD_ELEMENT_SIZE         16
#define MD_DATA_ALIGN           8
#define MD_NAME_BLOCK_ALIGN     16

typedef struct MdProp {
    char *name;
    uint8_t tag;                /* MD_TAG_PROP_* */
    uint64_t val;               /* 'v' */
    GByteArray *data;           /* 's' and 'd' */
    MdNode *arc;                /* 'a' */
    uint32_t name_off;
    uint32_t data_off;
} MdProp;

struct MdNode {
    char *type;
    GPtrArray *props;           /* MdProp * */
    uint64_t elem_off;          /* index of the 'N' element */
    uint32_t name_off;
};

struct MdBuilder {
    GPtrArray *nodes;           /* MdNode *, in creation order */
};

MdBuilder *md_builder_new(void)
{
    MdBuilder *b = g_new0(MdBuilder, 1);

    b->nodes = g_ptr_array_new();
    return b;
}

MdNode *md_node_new(MdBuilder *b, const char *type)
{
    MdNode *n = g_new0(MdNode, 1);

    n->type = g_strdup(type);
    n->props = g_ptr_array_new();
    g_ptr_array_add(b->nodes, n);
    return n;
}

static MdProp *md_prop_new(MdNode *n, const char *name, uint8_t tag)
{
    MdProp *p = g_new0(MdProp, 1);

    /* the element stores the name length in one byte */
    g_assert(strlen(name) < 256);
    p->name = g_strdup(name);
    p->tag = tag;
    g_ptr_array_add(n->props, p);
    return p;
}

void md_prop_val(MdNode *n, const char *name, uint64_t val)
{
    md_prop_new(n, name, MD_TAG_PROP_VAL)->val = val;
}

void md_prop_str(MdNode *n, const char *name, const char *str)
{
    MdProp *p = md_prop_new(n, name, MD_TAG_PROP_STR);

    p->data = g_byte_array_new();
    g_byte_array_append(p->data, (const uint8_t *)str, strlen(str) + 1);
}

void md_prop_strlist(MdNode *n, const char *name, const char *const *strs,
                     unsigned int count)
{
    MdProp *p = md_prop_new(n, name, MD_TAG_PROP_DATA);
    unsigned int i;

    p->data = g_byte_array_new();
    for (i = 0; i < count; i++) {
        g_byte_array_append(p->data, (const uint8_t *)strs[i],
                            strlen(strs[i]) + 1);
    }
}

void md_prop_data(MdNode *n, const char *name, const void *buf, size_t len)
{
    MdProp *p = md_prop_new(n, name, MD_TAG_PROP_DATA);

    p->data = g_byte_array_new();
    g_byte_array_append(p->data, buf, len);
}

void md_arc(MdNode *from, const char *name, MdNode *to)
{
    md_prop_new(from, name, MD_TAG_PROP_ARC)->arc = to;
}

void md_link(MdNode *parent, MdNode *child)
{
    md_arc(parent, "fwd", child);
    md_arc(child, "back", parent);
}

/* ---- serialisation ------------------------------------------------------ */

static void put_be32(uint8_t *p, uint32_t v)
{
    stl_be_p(p, v);
}

static void put_be64(uint8_t *p, uint64_t v)
{
    stq_be_p(p, v);
}

static void put_elem(GByteArray *out, uint8_t tag, uint8_t namelen,
                     uint32_t name_off, uint64_t v)
{
    uint8_t e[MD_ELEMENT_SIZE] = { 0 };

    e[0] = tag;
    e[1] = namelen;
    put_be32(&e[4], name_off);
    put_be64(&e[8], v);
    g_byte_array_append(out, e, sizeof(e));
}

static void put_elem_data(GByteArray *out, uint8_t tag, uint8_t namelen,
                          uint32_t name_off, uint32_t len, uint32_t off)
{
    uint8_t e[MD_ELEMENT_SIZE] = { 0 };

    e[0] = tag;
    e[1] = namelen;
    put_be32(&e[4], name_off);
    put_be32(&e[8], len);
    put_be32(&e[12], off);
    g_byte_array_append(out, e, sizeof(e));
}

/* offset of @s in the name block, appending it on first use */
static uint32_t name_intern(GHashTable *seen, GByteArray *names, const char *s)
{
    gpointer found;
    uint32_t off;

    if (g_hash_table_lookup_extended(seen, s, NULL, &found)) {
        return GPOINTER_TO_UINT(found);
    }
    off = names->len;
    g_byte_array_append(names, (const uint8_t *)s, strlen(s) + 1);
    g_hash_table_insert(seen, g_strdup(s), GUINT_TO_POINTER(off));
    return off;
}

static void pad_to(GByteArray *a, unsigned int align)
{
    static const uint8_t zeros[MD_NAME_BLOCK_ALIGN];
    unsigned int pad = (align - a->len % align) % align;

    g_assert(pad <= sizeof(zeros));
    g_byte_array_append(a, zeros, pad);
}

uint8_t *md_builder_finish(MdBuilder *b, size_t *len)
{
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, NULL);
    GByteArray *names = g_byte_array_new();
    GByteArray *data = g_byte_array_new();
    GByteArray *out = g_byte_array_new();
    uint64_t off = 0, list_end;
    uint8_t hdr[16];
    unsigned int i, j;

    g_assert(b->nodes->len > 0);
    g_assert(!strcmp(((MdNode *)g_ptr_array_index(b->nodes, 0))->type, "root"));

    /* element index of every node: 'N', one per property, 'E' */
    for (i = 0; i < b->nodes->len; i++) {
        MdNode *n = g_ptr_array_index(b->nodes, i);

        n->elem_off = off;
        off += 2 + n->props->len;
    }
    list_end = off;

    /* name and data blocks, in one pass over nodes and properties */
    for (i = 0; i < b->nodes->len; i++) {
        MdNode *n = g_ptr_array_index(b->nodes, i);

        n->name_off = name_intern(seen, names, n->type);
        for (j = 0; j < n->props->len; j++) {
            MdProp *p = g_ptr_array_index(n->props, j);

            p->name_off = name_intern(seen, names, p->name);
            if (p->data) {
                pad_to(data, MD_DATA_ALIGN);
                p->data_off = data->len;
                g_byte_array_append(data, p->data->data, p->data->len);
            }
        }
    }
    pad_to(names, MD_NAME_BLOCK_ALIGN);

    put_be32(&hdr[0], MD_TRANSPORT_VERSION);
    put_be32(&hdr[4], MD_ELEMENT_SIZE * (list_end + 1));
    put_be32(&hdr[8], names->len);
    put_be32(&hdr[12], data->len);
    g_byte_array_append(out, hdr, sizeof(hdr));

    for (i = 0; i < b->nodes->len; i++) {
        MdNode *n = g_ptr_array_index(b->nodes, i);
        uint64_t next = i + 1 < b->nodes->len ?
            ((MdNode *)g_ptr_array_index(b->nodes, i + 1))->elem_off : list_end;

        put_elem(out, MD_TAG_NODE, strlen(n->type), n->name_off, next);
        for (j = 0; j < n->props->len; j++) {
            MdProp *p = g_ptr_array_index(n->props, j);
            uint8_t nl = strlen(p->name);

            switch (p->tag) {
            case MD_TAG_PROP_VAL:
                put_elem(out, p->tag, nl, p->name_off, p->val);
                break;
            case MD_TAG_PROP_ARC:
                put_elem(out, p->tag, nl, p->name_off, p->arc->elem_off);
                break;
            default:
                put_elem_data(out, p->tag, nl, p->name_off, p->data->len,
                              p->data_off);
            }
        }
        put_elem(out, MD_TAG_NODE_END, 0, 0, 0);
    }
    put_elem(out, MD_TAG_LIST_END, 0, 0, 0);

    g_byte_array_append(out, names->data, names->len);
    g_byte_array_append(out, data->data, data->len);

    /* release the builder */
    for (i = 0; i < b->nodes->len; i++) {
        MdNode *n = g_ptr_array_index(b->nodes, i);

        for (j = 0; j < n->props->len; j++) {
            MdProp *p = g_ptr_array_index(n->props, j);

            if (p->data) {
                g_byte_array_free(p->data, TRUE);
            }
            g_free(p->name);
            g_free(p);
        }
        g_ptr_array_free(n->props, TRUE);
        g_free(n->type);
        g_free(n);
    }
    g_ptr_array_free(b->nodes, TRUE);
    g_free(b);
    g_hash_table_destroy(seen);
    g_byte_array_free(names, TRUE);
    g_byte_array_free(data, TRUE);

    *len = out->len;
    return g_byte_array_free(out, FALSE);
}
