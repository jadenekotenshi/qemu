/*
 * A very small SNMP agent for the "snmp" Domain Service; see sun4v_snmp.h
 *
 * The MIB is ENTITY-MIB (RFC 2737) reduced to a single chassis entity:
 *
 *   entPhysicalEntry.<column>.1        columns 2..16 (column 1, the index, is
 *                                      not accessible)
 *   entLastChangeTime.0                TimeTicks
 *
 * plus one object of the Sun platform MIB (SUN-PLATFORM-MIB, 1.3.6.1.4.1.42.2.
 * 70.101): sunPlatEquipmentOperationalState.1 = enabled(2), which the plugin
 * shows as the OperationalStatus property of the chassis node.
 *
 * That is what the guest's PICL snmpplugin reads to build /physical-platform.
 * The other Sun specific tables (sensors, fans, ...) are empty: a walk through
 * them ends at once.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "hw/sparc/sun4v_snmp.h"

/* BER tags */
#define BER_INTEGER     0x02
#define BER_OCTET       0x04
#define BER_NULL        0x05
#define BER_OID         0x06
#define BER_SEQUENCE    0x30
#define BER_TIMETICKS   0x43
#define BER_NOSUCHOBJ   0x80    /* SNMPv2c exceptions */
#define BER_ENDOFMIB    0x82

/* PDU types */
#define PDU_GET         0xa0
#define PDU_GETNEXT     0xa1
#define PDU_RESPONSE    0xa2
#define PDU_GETBULK     0xa5

#define SNMP_V1         0
#define SNMP_V2C        1
#define SNMP_ERR_NOSUCHNAME 2

#define MAX_SUBIDS      24
#define MAX_VARS        64
#define MAX_MIB         32
#define WORK_BYTES      (32 * 1024)

typedef struct Oid {
    uint32_t sub[MAX_SUBIDS];
    unsigned n;
} Oid;

typedef enum MibType { MIB_INT, MIB_STR, MIB_TICKS } MibType;

typedef struct MibEntry {
    Oid oid;
    MibType type;
    int32_t ival;
    const char *sval;
} MibEntry;

/* ---- OIDs ---------------------------------------------------------------- */

static int oid_cmp(const Oid *a, const Oid *b)
{
    unsigned i;

    for (i = 0; i < a->n && i < b->n; i++) {
        if (a->sub[i] != b->sub[i]) {
            return a->sub[i] < b->sub[i] ? -1 : 1;
        }
    }
    return a->n == b->n ? 0 : (a->n < b->n ? -1 : 1);
}

/* 1.3.6.1.2.1.47.1 (entityMIBObjects) followed by @tail */
static Oid entity_oid(const uint32_t *tail, unsigned ntail)
{
    static const uint32_t base[] = { 1, 3, 6, 1, 2, 1, 47, 1 };
    Oid o = { .n = 0 };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(base); i++) {
        o.sub[o.n++] = base[i];
    }
    for (i = 0; i < ntail && o.n < MAX_SUBIDS; i++) {
        o.sub[o.n++] = tail[i];
    }
    return o;
}

/*
 * The MIB, in OID order.  entPhysicalEntry columns: 2 descr, 4 containedIn,
 * 5 class (3 = chassis), 6 parentRelPos, 7 name, 8 hardwareRev, 9 firmwareRev,
 * 10 softwareRev, 11 serialNum, 12 mfgName, 13 modelName, 14 alias, 15 assetID,
 * 16 isFRU (2 = false).
 */
static unsigned mib_build(const Sun4vSnmpPlatform *p, MibEntry *m)
{
    unsigned n = 0, col;
    static const struct {
        unsigned col;
        MibType type;
        int32_t ival;
    } cols[] = {
        { 2, MIB_STR, 0 },  { 4, MIB_INT, 0 },  { 5, MIB_INT, 3 },
        { 6, MIB_INT, -1 }, { 7, MIB_STR, 0 },  { 8, MIB_STR, 0 },
        { 9, MIB_STR, 0 },  { 10, MIB_STR, 0 }, { 11, MIB_STR, 0 },
        { 12, MIB_STR, 0 }, { 13, MIB_STR, 0 }, { 14, MIB_STR, 0 },
        { 15, MIB_STR, 0 }, { 16, MIB_INT, 2 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(cols); i++) {
        const uint32_t tail[] = { 1, 1, 1, cols[i].col, 1 };
        const char *s = "";

        col = cols[i].col;
        switch (col) {
        case 2:
            s = p->descr;
            break;
        case 7:
            s = p->name;
            break;
        case 9:
            s = p->firmware;
            break;
        case 11:
            s = p->serial;
            break;
        case 12:
            s = p->manufacturer;
            break;
        case 13:
            s = p->model;
            break;
        default:
            break;
        }
        m[n].oid = entity_oid(tail, ARRAY_SIZE(tail));
        m[n].type = cols[i].type;
        m[n].ival = cols[i].ival;
        m[n].sval = s ? s : "";
        n++;
    }
    {
        /* entLastChangeTime.0: nothing changes in a virtual platform */
        const uint32_t tail[] = { 4, 1, 0 };

        m[n].oid = entity_oid(tail, ARRAY_SIZE(tail));
        m[n].type = MIB_TICKS;
        m[n].ival = 0;
        m[n].sval = "";
        n++;
    }
    {
        /*
         * sunPlatEquipmentOperationalState.1: SSOS_DISABLED 1, SSOS_ENABLED 2
         * (picloids.h).  1.3.6.1.4.1 sorts after 1.3.6.1.2.1, so this entry
         * stays last and the table remains in OID order.
         */
        static const uint32_t sun[] = { 1, 3, 6, 1, 4, 1, 42, 2, 70, 101,
                                        1, 1, 2, 1, 2, 1 };
        unsigned k;

        m[n].oid.n = 0;
        for (k = 0; k < ARRAY_SIZE(sun); k++) {
            m[n].oid.sub[m[n].oid.n++] = sun[k];
        }
        m[n].type = MIB_INT;
        m[n].ival = 2;
        m[n].sval = "";
        n++;
    }
    return n;
}

static const MibEntry *mib_get(const MibEntry *m, unsigned n, const Oid *o)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (!oid_cmp(&m[i].oid, o)) {
            return &m[i];
        }
    }
    return NULL;
}

/* the first entry after @o, in OID order */
static const MibEntry *mib_next(const MibEntry *m, unsigned n, const Oid *o)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (oid_cmp(&m[i].oid, o) > 0) {
            return &m[i];
        }
    }
    return NULL;
}

/* ---- BER writing --------------------------------------------------------- */

typedef struct Out {
    uint8_t *p;
    size_t len, cap;
    bool err;
} Out;

static void out_byte(Out *o, uint8_t b)
{
    if (o->len < o->cap) {
        o->p[o->len++] = b;
    } else {
        o->err = true;
    }
}

static void out_bytes(Out *o, const void *b, size_t n)
{
    if (o->len + n <= o->cap) {
        memcpy(o->p + o->len, b, n);
        o->len += n;
    } else {
        o->err = true;
    }
}

static void out_length(Out *o, size_t n)
{
    if (n < 0x80) {
        out_byte(o, n);
    } else if (n < 0x100) {
        out_byte(o, 0x81);
        out_byte(o, n);
    } else {
        out_byte(o, 0x82);
        out_byte(o, n >> 8);
        out_byte(o, n & 0xff);
    }
}

/* tag, length and content of @in as one element appended to @o */
static void out_tlv(Out *o, uint8_t tag, const Out *in)
{
    out_byte(o, tag);
    out_length(o, in->len);
    out_bytes(o, in->p, in->len);
    o->err |= in->err;
}

static void out_int_tag(Out *o, uint8_t tag, int64_t v, bool is_unsigned)
{
    uint8_t b[9];
    unsigned n = 0, i;
    uint64_t u = v;

    /* minimal two's complement (or unsigned, with a leading zero if needed) */
    for (i = 0; i < 8; i++) {
        b[n++] = u >> (56 - 8 * i);
    }
    /* drop redundant leading bytes */
    i = 0;
    while (n - i > 1) {
        if (is_unsigned) {
            if (b[i] == 0x00 && !(b[i + 1] & 0x80)) {
                i++;
                continue;
            }
        } else if ((b[i] == 0x00 && !(b[i + 1] & 0x80)) ||
                   (b[i] == 0xff && (b[i + 1] & 0x80))) {
            i++;
            continue;
        }
        break;
    }
    out_byte(o, tag);
    out_length(o, n - i);
    out_bytes(o, b + i, n - i);
}

static void out_oid(Out *o, const Oid *oid)
{
    uint8_t b[MAX_SUBIDS * 5 + 1];
    unsigned n = 0, i;

    if (oid->n < 2) {
        o->err = true;
        return;
    }
    b[n++] = oid->sub[0] * 40 + oid->sub[1];
    for (i = 2; i < oid->n; i++) {
        uint32_t v = oid->sub[i];
        uint8_t t[5];
        unsigned k = 0;

        do {
            t[k++] = v & 0x7f;
            v >>= 7;
        } while (v);
        while (k) {
            k--;
            b[n++] = t[k] | (k ? 0x80 : 0);     /* more bytes follow if k > 0 */
        }
    }
    out_byte(o, BER_OID);
    out_length(o, n);
    out_bytes(o, b, n);
}

/* one variable binding: SEQUENCE { OID, value } */
static void out_varbind(Out *o, const Oid *oid, const MibEntry *e,
                        uint8_t exception)
{
    uint8_t buf[256];
    Out vb = { buf, 0, sizeof(buf), false };

    out_oid(&vb, oid);
    if (e) {
        switch (e->type) {
        case MIB_INT:
            out_int_tag(&vb, BER_INTEGER, e->ival, false);
            break;
        case MIB_TICKS:
            out_int_tag(&vb, BER_TIMETICKS, (uint32_t)e->ival, true);
            break;
        case MIB_STR:
            out_byte(&vb, BER_OCTET);
            out_length(&vb, strlen(e->sval));
            out_bytes(&vb, e->sval, strlen(e->sval));
            break;
        }
    } else {
        out_byte(&vb, exception);       /* NULL, or an SNMPv2 exception */
        out_byte(&vb, 0);
    }
    out_tlv(o, BER_SEQUENCE, &vb);
}

/* ---- BER reading --------------------------------------------------------- */

typedef struct In {
    const uint8_t *p, *end;
} In;

/* read one element; false on malformed input (multi-byte tags, long lengths) */
static bool in_tlv(In *r, uint8_t *tag, In *content)
{
    size_t n;

    if (r->end - r->p < 2) {
        return false;
    }
    *tag = *r->p++;
    if ((*tag & 0x1f) == 0x1f) {
        return false;
    }
    n = *r->p++;
    if (n & 0x80) {
        unsigned k = n & 0x7f, i;

        if (k < 1 || k > 3 || r->end - r->p < k) {
            return false;
        }
        for (n = 0, i = 0; i < k; i++) {
            n = (n << 8) | *r->p++;
        }
    }
    if ((size_t)(r->end - r->p) < n) {
        return false;
    }
    content->p = r->p;
    content->end = r->p + n;
    r->p += n;
    return true;
}

static bool in_int(In *r, int64_t *v)
{
    uint8_t tag;
    In c;
    int64_t x;

    if (!in_tlv(r, &tag, &c) || tag != BER_INTEGER || c.p == c.end ||
        c.end - c.p > 8) {
        return false;
    }
    x = (int8_t)*c.p++;
    while (c.p < c.end) {
        x = (x << 8) | *c.p++;
    }
    *v = x;
    return true;
}

static bool in_oid(In *r, Oid *o)
{
    uint8_t tag;
    In c;
    uint32_t v = 0;

    if (!in_tlv(r, &tag, &c) || tag != BER_OID || c.p == c.end) {
        return false;
    }
    o->n = 0;
    o->sub[o->n++] = *c.p / 40;
    o->sub[o->n++] = *c.p % 40;
    c.p++;
    while (c.p < c.end) {
        v = (v << 7) | (*c.p & 0x7f);
        if (!(*c.p & 0x80)) {
            if (o->n >= MAX_SUBIDS) {
                return false;
            }
            o->sub[o->n++] = v;
            v = 0;
        }
        c.p++;
    }
    return true;
}

/* ---- the agent ----------------------------------------------------------- */

typedef struct Request {
    int64_t version, reqid, f1, f2;     /* f1/f2: error status/index or bulk */
    uint8_t pdu;
    In community;
    Oid vars[MAX_VARS];
    unsigned nvars;
} Request;

static bool request_parse(const uint8_t *req, size_t len, Request *q)
{
    In top = { req, req + len }, msg, pdu, vl, vb;
    uint8_t tag;

    if (!in_tlv(&top, &tag, &msg) || tag != BER_SEQUENCE ||
        !in_int(&msg, &q->version) ||
        (q->version != SNMP_V1 && q->version != SNMP_V2C) ||
        !in_tlv(&msg, &tag, &q->community) || tag != BER_OCTET ||
        !in_tlv(&msg, &q->pdu, &pdu) ||
        !in_int(&pdu, &q->reqid) || !in_int(&pdu, &q->f1) ||
        !in_int(&pdu, &q->f2) ||
        !in_tlv(&pdu, &tag, &vl) || tag != BER_SEQUENCE) {
        return false;
    }
    q->nvars = 0;
    while (vl.p < vl.end) {
        if (q->nvars >= MAX_VARS || !in_tlv(&vl, &tag, &vb) ||
            tag != BER_SEQUENCE || !in_oid(&vb, &q->vars[q->nvars])) {
            return false;
        }
        q->nvars++;     /* the value (NULL in a request) is ignored */
    }
    return true;
}

size_t sun4v_snmp_respond(const Sun4vSnmpPlatform *plat,
                          const uint8_t *req, size_t len,
                          uint8_t *resp, size_t resp_max)
{
    Request *q = g_new0(Request, 1);
    MibEntry mib[MAX_MIB];
    unsigned nmib = mib_build(plat, mib), i;
    uint8_t *w = g_malloc(3 * WORK_BYTES);
    Out vars = { w, 0, WORK_BYTES, false };
    Out pdu = { w + WORK_BYTES, 0, WORK_BYTES, false };
    Out msg = { w + 2 * WORK_BYTES, 0, WORK_BYTES, false };
    int64_t errstat = 0, errindex = 0;
    bool v1, ok = false;
    size_t ret = 0;

    if (!request_parse(req, len, q) || q->nvars == 0) {
        goto out;
    }
    v1 = q->version == SNMP_V1;

    switch (q->pdu) {
    case PDU_GET:
        for (i = 0; i < q->nvars; i++) {
            const MibEntry *e = mib_get(mib, nmib, &q->vars[i]);

            if (!e && v1 && !errstat) {
                errstat = SNMP_ERR_NOSUCHNAME;
                errindex = i + 1;
            }
            out_varbind(&vars, &q->vars[i], e, v1 ? BER_NULL : BER_NOSUCHOBJ);
        }
        break;
    case PDU_GETNEXT:
        for (i = 0; i < q->nvars; i++) {
            const MibEntry *e = mib_next(mib, nmib, &q->vars[i]);

            if (!e && v1 && !errstat) {
                errstat = SNMP_ERR_NOSUCHNAME;
                errindex = i + 1;
            }
            out_varbind(&vars, e ? &e->oid : &q->vars[i], e,
                        v1 ? BER_NULL : BER_ENDOFMIB);
        }
        break;
    case PDU_GETBULK: {
        int64_t nonrep = MIN(MAX(q->f1, 0), (int64_t)q->nvars);
        int64_t maxrep = MIN(MAX(q->f2, 0), 64), r;
        Oid cur[MAX_VARS];

        if (v1) {
            goto out;               /* GetBulk is SNMPv2c only */
        }
        for (i = 0; i < nonrep; i++) {
            const MibEntry *e = mib_next(mib, nmib, &q->vars[i]);

            out_varbind(&vars, e ? &e->oid : &q->vars[i], e, BER_ENDOFMIB);
        }
        for (i = nonrep; i < q->nvars; i++) {
            cur[i] = q->vars[i];
        }
        for (r = 0; r < maxrep && nonrep < q->nvars; r++) {
            bool any = false;

            for (i = nonrep; i < q->nvars; i++) {
                const MibEntry *e = mib_next(mib, nmib, &cur[i]);

                out_varbind(&vars, e ? &e->oid : &cur[i], e, BER_ENDOFMIB);
                if (e) {
                    cur[i] = e->oid;
                    any = true;
                }
            }
            if (!any) {
                break;              /* every column is at the end of the MIB */
            }
        }
        break;
    }
    default:
        goto out;
    }

    /* GetResponse: request id, error status, error index, the bindings */
    out_int_tag(&pdu, BER_INTEGER, q->reqid, false);
    out_int_tag(&pdu, BER_INTEGER, errstat, false);
    out_int_tag(&pdu, BER_INTEGER, errindex, false);
    out_tlv(&pdu, BER_SEQUENCE, &vars);

    out_int_tag(&msg, BER_INTEGER, q->version, false);
    out_byte(&msg, BER_OCTET);
    out_length(&msg, q->community.end - q->community.p);
    out_bytes(&msg, q->community.p, q->community.end - q->community.p);
    out_tlv(&msg, PDU_RESPONSE, &pdu);

    {
        Out final = { resp, 0, resp_max, false };

        out_tlv(&final, BER_SEQUENCE, &msg);
        ok = !final.err && !msg.err;
        ret = ok ? final.len : 0;
    }
out:
    g_free(w);
    g_free(q);
    return ret;
}
