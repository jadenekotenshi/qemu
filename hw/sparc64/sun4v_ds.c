/*
 * Domain Services of the "sun4v-ldom" machine (control domain side)
 *
 * Message format (all big endian), as the Solaris ds driver speaks it over a
 * reliable LDC channel: an 8-byte header {type, payload_len} and a payload.
 *
 *   INIT_REQ {u16 major, u16 minor}   -> INIT_ACK {u16 minor}
 *   REG_REQ  {u64 handle, u16 major, u16 minor, char id[]}
 *   REG_ACK  {u64 handle, u16 minor}      (payload padded to 16 bytes)
 *   REG_NACK {u64 handle, u64 result, u16 major}
 *   DATA     {u64 handle, service data}
 *
 * The in-kernel services of the guest (ds_cap_init: "pri", "md-update",
 * "domain-shutdown", ...) register themselves: the guest sends a REG_REQ with
 * a handle of its own choosing and the service is usable once we answer
 * REG_ACK.  From then on its DATA messages carry that handle, and so do our
 * replies.  (The REG_REQ of a *client* service has bit 31 of the handle set;
 * the guest does not use those for the services below, and we refuse them.)
 *
 * Services (the guest registers them, we acknowledge them):
 *
 *   "pri"              the request {u64 seq, u64 type 0} is answered with
 *                      {seq, type 1} followed by the PRI.  The machine
 *                      description is served as the PRI: both are the same
 *                      binary format.
 *   "domain-shutdown"  we ask: {u64 req_num, u32 delay_ms}; it answers
 *                      {req_num, u32 result, reason}.  Wired to
 *                      system_powerdown.
 *   "domain-panic"     we ask: {u64 req_num}; same answer.  Wired to
 *                      inject-nmi.
 *   "md-update"        we would ask {u64 req_num} after changing the machine
 *                      description (nothing changes it yet); answer {req_num,
 *                      u32 result}.
 *   "domain-suspend"   registered (v1.1 in this Solaris) but never asked: live
 *                      migration is not supported.
 *
 *   "var-config",      the guest changes an OpenBoot variable of the store
 *   "var-config-backup" (sun4v_vars.h): {u32 cmd, ...}, cmd 0 = set with
 *                      "name\0value\0", cmd 1 = delete with "name\0"; the
 *                      answer is {u32 cmd + 2, u32 result}.  The guest only
 *                      offers these when it is a logical domain
 *                      (domaining=on): its eeprom(1) and reboot(1) go
 *                      through here.
 *
 *   "snmp"             the guest's PICL asks the service processor's SNMP agent
 *                      for environmental data: {u64 msg_num, u64 type, PDU},
 *                      type 0 = request, 1 = reply, 2 = error (no payload).
 *                      The agent is sun4v_snmp.c, a minimal ENTITY-MIB (one
 *                      chassis entity) that is enough for PICL to build
 *                      /physical-platform; a request it cannot parse gets the
 *                      error message of the spec ("unable to contact the SNMP
 *                      agent").
 *
 * The guest also offers "fma-*-service", "dr-cpu" and "dr-vio" in the modes
 * that load their modules; those are still refused.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/sparc/sun4v_ds.h"
#include "hw/sparc/sun4v_snmp.h"

#define DS_INIT_REQ         0x0
#define DS_INIT_ACK         0x1
#define DS_INIT_NACK        0x2
#define DS_REG_REQ          0x3
#define DS_REG_ACK          0x4
#define DS_REG_NACK         0x5
#define DS_UNREG            0x6
#define DS_UNREG_ACK        0x7
#define DS_UNREG_NACK       0x8
#define DS_DATA             0x9
#define DS_NACK             0xa

#define DS_REG_VER_NACK     0x1
#define DS_REG_DUP          0x2
#define DS_INV_HDL          0x3
#define DS_TYPE_UNKNOWN     0x4

#define DS_HDR_SZ           8
#define DS_STREAM_MTU       4096    /* MTU the guest opens the channel with */
#define DS_HDL_CLIENT_BIT   0x80000000ULL

#define DS_PRI_REQUEST      0
#define DS_PRI_DATA         1

#define DS_TRACE(ds, fmt, ...) \
    do { \
        if ((ds)->hv->ldc_debug) { \
            fprintf(stderr, "ds[0x%x]: " fmt "\n", (ds)->ep->id, \
                    ## __VA_ARGS__); \
        } \
    } while (0)

/* a service we provide to the guest */
typedef struct DsService DsService;

struct DsService {
    const char *id;
    uint16_t major, minor;  /* the version we speak */
    /* a DATA message of the guest for this service (handle already stripped) */
    void (*data)(Sun4vDs *ds, DsService *s, const uint8_t *d, size_t len);
    bool active;            /* the guest registered it and we acknowledged */
    uint64_t handle;        /* the guest's handle, from its REG_REQ */
};

#define DS_NSVC     8

struct Sun4vDs {
    Sun4vHv *hv;
    Sun4vLdcEndpoint *ep;
    bool ready;             /* INIT handshake done */
    Sun4vVars *vars;        /* the OpenBoot variables */
    uint64_t req_num;       /* number of the last request we sent */
    DsService svc[DS_NSVC];
};

static void ds_data_pri(Sun4vDs *ds, DsService *s, const uint8_t *d,
                        size_t len);
static void ds_data_response(Sun4vDs *ds, DsService *s, const uint8_t *d,
                             size_t len);
static void ds_data_var(Sun4vDs *ds, DsService *s, const uint8_t *d,
                        size_t len);
static void ds_data_snmp(Sun4vDs *ds, DsService *s, const uint8_t *d,
                         size_t len);

static const DsService ds_svc_template[DS_NSVC] = {
    { .id = "pri", .major = 1, .minor = 0, .data = ds_data_pri },
    { .id = "md-update", .major = 1, .minor = 0, .data = ds_data_response },
    { .id = "domain-shutdown", .major = 1, .minor = 0,
      .data = ds_data_response },
    { .id = "domain-panic", .major = 1, .minor = 0,
      .data = ds_data_response },
    { .id = "domain-suspend", .major = 1, .minor = 1,
      .data = ds_data_response },
    { .id = "var-config", .major = 1, .minor = 0, .data = ds_data_var },
    { .id = "var-config-backup", .major = 1, .minor = 0,
      .data = ds_data_var },
    { .id = "snmp", .major = 1, .minor = 0, .data = ds_data_snmp },
};

/*
 * The guest reads the channel as a byte stream, but the LDC driver hands the
 * stream layer one LDC message (START..STOP) at a time, into a buffer of the
 * channel's MTU (DS_STREAM_MTU, 4096): a longer message is thrown away.  A DS
 * message is therefore sent as a series of LDC messages of at most that size;
 * the DS layer of the guest puts the stream back together by the payload_len
 * of the DS header.
 */
static void ds_send(Sun4vDs *ds, uint32_t type, const void *payload,
                    size_t len)
{
    size_t total = DS_HDR_SZ + len, off = 0;
    uint8_t *m = g_malloc(total);

    stl_be_p(m, type);
    stl_be_p(m + 4, len);
    memcpy(m + DS_HDR_SZ, payload, len);
    while (off < total) {
        size_t n = MIN(total - off, DS_STREAM_MTU);

        if (!sun4v_ldc_send(ds->ep, m + off, n)) {
            DS_TRACE(ds, "message %u dropped, no receive queue", type);
            break;
        }
        off += n;
    }
    g_free(m);
}

static DsService *ds_find_by_id(Sun4vDs *ds, const char *id)
{
    int i;

    for (i = 0; i < DS_NSVC; i++) {
        if (!strcmp(ds->svc[i].id, id)) {
            return &ds->svc[i];
        }
    }
    return NULL;
}

static DsService *ds_find_by_handle(Sun4vDs *ds, uint64_t handle)
{
    int i;

    for (i = 0; i < DS_NSVC; i++) {
        if (ds->svc[i].active && ds->svc[i].handle == handle) {
            return &ds->svc[i];
        }
    }
    return NULL;
}

static void ds_send_reg_ack(Sun4vDs *ds, uint64_t handle, uint16_t minor)
{
    uint8_t p[16] = { 0 };

    stq_be_p(p, handle);
    stw_be_p(p + 8, minor);
    ds_send(ds, DS_REG_ACK, p, sizeof(p));
}

static void ds_send_reg_nack(Sun4vDs *ds, uint64_t handle, uint64_t result,
                             uint16_t major)
{
    uint8_t p[24] = { 0 };

    stq_be_p(p, handle);
    stq_be_p(p + 8, result);
    stw_be_p(p + 16, major);
    ds_send(ds, DS_REG_NACK, p, sizeof(p));
}

static void ds_handle_reg_req(Sun4vDs *ds, const uint8_t *p, size_t len)
{
    uint64_t handle;
    uint16_t major, minor;
    char id[64];
    size_t idlen;
    DsService *s;

    if (len < 13) {
        DS_TRACE(ds, "short REG_REQ");
        return;
    }
    handle = ldq_be_p(p);
    major = lduw_be_p(p + 8);
    minor = lduw_be_p(p + 10);
    idlen = strnlen((const char *)p + 12, MIN(len - 12, sizeof(id) - 1));
    memcpy(id, p + 12, idlen);
    id[idlen] = 0;
    DS_TRACE(ds, "<reg_req '%s' v%u.%u hdl 0x%" PRIx64, id, major, minor,
             handle);

    s = ds_find_by_id(ds, id);
    if (!s || (handle & DS_HDL_CLIENT_BIT)) {
        DS_TRACE(ds, "service '%s' not provided here, refused", id);
        ds_send_reg_nack(ds, handle, DS_REG_VER_NACK, 0);
        return;
    }
    if (major != s->major) {
        /* the guest may retry with the major version named in the NACK */
        ds_send_reg_nack(ds, handle, DS_REG_VER_NACK, s->major);
        return;
    }
    if (s->active && s->handle != handle) {
        /* one registration per service id (the same handle again is a retry) */
        ds_send_reg_nack(ds, handle, DS_REG_DUP, s->major);
        return;
    }
    s->handle = handle;
    s->active = true;
    DS_TRACE(ds, "reg_ack> '%s' minor %u", s->id, MIN(minor, s->minor));
    ds_send_reg_ack(ds, handle, MIN(minor, s->minor));
}

static void ds_data_pri(Sun4vDs *ds, DsService *s, const uint8_t *d,
                        size_t len)
{
    uint8_t *m;
    size_t md_len = ds->hv->md_len;

    if (len < 16) {
        DS_TRACE(ds, "pri: short message");
        return;
    }
    if (ldq_be_p(d + 8) != DS_PRI_REQUEST) {
        DS_TRACE(ds, "pri: type %" PRIu64 " ignored", ldq_be_p(d + 8));
        return;
    }
    m = g_malloc(24 + md_len);
    stq_be_p(m, s->handle);
    stq_be_p(m + 8, ldq_be_p(d));           /* the request's sequence number */
    stq_be_p(m + 16, DS_PRI_DATA);
    memcpy(m + 24, ds->hv->md, md_len);
    DS_TRACE(ds, "pri: request %" PRIu64 " answered with %zu bytes",
             ldq_be_p(d), md_len);
    ds_send(ds, DS_DATA, m, 24 + md_len);
    g_free(m);
}

/*
 * The answer to one of our requests: {u64 req_num, u32 result} and, for
 * shutdown and panic, a NUL-terminated reason.  Nothing is waiting for it; it
 * is traced, which is where "the guest refused" shows up.
 */
static void ds_data_response(Sun4vDs *ds, DsService *s, const uint8_t *d,
                             size_t len)
{
    if (len < 12) {
        DS_TRACE(ds, "%s: short response (%zu bytes)", s->id, len);
        return;
    }
    DS_TRACE(ds, "%s: response to request %" PRIu64 ": result %u%s%.*s",
             s->id, ldq_be_p(d), ldl_be_p(d + 8), len > 12 ? ", reason: " : "",
             (int)(len > 12 ? len - 12 : 0), (const char *)d + 12);
}

#define VAR_CONFIG_SET_REQ      0
#define VAR_CONFIG_DELETE_REQ   1

/* the guest wants an OpenBoot variable changed; answer {cmd + 2, result} */
static void ds_data_var(Sun4vDs *ds, DsService *s, const uint8_t *d,
                        size_t len)
{
    uint8_t m[16];
    uint32_t cmd, result = SUN4V_VARS_INVALID_VAR;
    const char *name = (const char *)d + 4;
    size_t rest, nlen;

    if (len < 4) {
        DS_TRACE(ds, "%s: short request (%zu bytes)", s->id, len);
        return;
    }
    cmd = ldl_be_p(d);
    rest = len - 4;
    nlen = strnlen(name, rest);
    if (nlen < rest && cmd == VAR_CONFIG_SET_REQ) {
        const char *value = name + nlen + 1;
        g_autofree char *val = g_strndup(value,
                                         strnlen(value, rest - nlen - 1));

        result = sun4v_vars_set(ds->vars, name, val);
        DS_TRACE(ds, "%s: set '%s' = '%s': result %u", s->id, name, val,
                 result);
    } else if (nlen < rest && cmd == VAR_CONFIG_DELETE_REQ) {
        result = sun4v_vars_delete(ds->vars, name);
        DS_TRACE(ds, "%s: delete '%s': result %u", s->id, name, result);
    } else {
        DS_TRACE(ds, "%s: bad request (cmd %u, %zu bytes)", s->id, cmd, len);
    }
    stq_be_p(m, s->handle);
    stl_be_p(m + 8, cmd + 2);
    stl_be_p(m + 12, result);
    ds_send(ds, DS_DATA, m, sizeof(m));
}

#define SNMP_REQUEST    0
#define SNMP_REPLY      1
#define SNMP_ERROR      2
#define SNMP_REPLY_MAX  (16 * 1024)
#define SNMP_HDR        24      /* handle, msg_num, type */

static const Sun4vSnmpPlatform ds_snmp_platform = {
    .descr = "Virtual platform of the QEMU sun4v-ldom machine",
    .name = "QEMU,sun4v-ldom",
    .firmware = "OpenBIOS sun4v",
    .serial = "0",
    .manufacturer = "QEMU",
    .model = "sun4v-ldom",
};

/*
 * A request {msg_num, type 0, SNMP message} is answered by the agent with
 * {msg_num, type 1, SNMP message}, or {msg_num, type 2} when the agent cannot
 * make sense of it (FWARC 2007/133).
 */
static void ds_data_snmp(Sun4vDs *ds, DsService *s, const uint8_t *d,
                         size_t len)
{
    g_autofree uint8_t *rep = NULL;
    size_t n;

    if (len < 16) {
        DS_TRACE(ds, "%s: short message (%zu bytes)", s->id, len);
        return;
    }
    if (ldq_be_p(d + 8) != SNMP_REQUEST) {
        DS_TRACE(ds, "%s: message type %" PRIu64 " ignored", s->id,
                 ldq_be_p(d + 8));
        return;
    }
    rep = g_malloc(SNMP_HDR + SNMP_REPLY_MAX);
    n = sun4v_snmp_respond(&ds_snmp_platform, d + 16, len - 16,
                           rep + SNMP_HDR, SNMP_REPLY_MAX);
    DS_TRACE(ds, "%s: request %" PRIu64 " (%zu bytes of PDU): %s", s->id,
             ldq_be_p(d), len - 16, n ? "answered" : "not understood");
    stq_be_p(rep, s->handle);
    stq_be_p(rep + 8, ldq_be_p(d));
    stq_be_p(rep + 16, n ? SNMP_REPLY : SNMP_ERROR);
    ds_send(ds, DS_DATA, rep, SNMP_HDR + n);
}

/* our DATA message for service @id; false if the guest has not registered it */
static bool ds_request(Sun4vDs *ds, const char *id, const void *req,
                       size_t len)
{
    DsService *s = ds_find_by_id(ds, id);
    uint8_t *m;

    if (!s || !s->active) {
        return false;
    }
    m = g_malloc(8 + len);
    stq_be_p(m, s->handle);
    memcpy(m + 8, req, len);
    DS_TRACE(ds, "data> '%s' request %" PRIu64, id, ds->req_num);
    ds_send(ds, DS_DATA, m, 8 + len);
    g_free(m);
    return true;
}

bool sun4v_ds_request_shutdown(Sun4vDs *ds, uint32_t delay_ms)
{
    uint8_t req[16] = { 0 };    /* the guest checks the padded struct size */

    stq_be_p(req, ++ds->req_num);
    stl_be_p(req + 8, delay_ms);
    return ds_request(ds, "domain-shutdown", req, sizeof(req));
}

bool sun4v_ds_request_panic(Sun4vDs *ds)
{
    uint8_t req[8];

    stq_be_p(req, ++ds->req_num);
    return ds_request(ds, "domain-panic", req, sizeof(req));
}

bool sun4v_ds_request_md_update(Sun4vDs *ds)
{
    uint8_t req[8];

    stq_be_p(req, ++ds->req_num);
    return ds_request(ds, "md-update", req, sizeof(req));
}

static void ds_msg(void *opaque, Sun4vLdcEndpoint *ep, const uint8_t *msg,
                   size_t len)
{
    Sun4vDs *ds = opaque;
    uint32_t type, plen;
    const uint8_t *p = msg + DS_HDR_SZ;

    if (len < DS_HDR_SZ) {
        return;
    }
    type = ldl_be_p(msg);
    plen = ldl_be_p(msg + 4);
    if (plen > len - DS_HDR_SZ) {
        DS_TRACE(ds, "payload length %u exceeds the message (%zu)", plen, len);
        return;
    }
    switch (type) {
    case DS_INIT_REQ:
        if (plen >= 4) {
            uint8_t ack[2];

            DS_TRACE(ds, "<init_req v%u.%u", lduw_be_p(p), lduw_be_p(p + 2));
            if (lduw_be_p(p) == 1) {
                stw_be_p(ack, 0);
                ds_send(ds, DS_INIT_ACK, ack, sizeof(ack));
                ds->ready = true;
            } else {
                stw_be_p(ack, 1);
                ds_send(ds, DS_INIT_NACK, ack, sizeof(ack));
            }
        }
        break;
    case DS_REG_REQ:
        if (ds->ready) {
            ds_handle_reg_req(ds, p, plen);
        }
        break;
    case DS_UNREG:
        if (plen >= 8) {
            DsService *s = ds_find_by_handle(ds, ldq_be_p(p));
            uint8_t h[8];

            DS_TRACE(ds, "<unreg hdl 0x%" PRIx64, ldq_be_p(p));
            if (s) {
                s->active = false;
            }
            memcpy(h, p, 8);
            ds_send(ds, s ? DS_UNREG_ACK : DS_UNREG_NACK, h, sizeof(h));
        }
        break;
    case DS_DATA:
        if (plen >= 8) {
            DsService *s = ds_find_by_handle(ds, ldq_be_p(p));

            if (!s) {
                uint8_t n[16];

                DS_TRACE(ds, "<data for unknown hdl 0x%" PRIx64, ldq_be_p(p));
                stq_be_p(n, ldq_be_p(p));
                stq_be_p(n + 8, DS_INV_HDL);
                ds_send(ds, DS_NACK, n, sizeof(n));
            } else {
                s->data(ds, s, p + 8, plen - 8);
            }
        }
        break;
    default: {
        uint8_t n[16] = { 0 };

        DS_TRACE(ds, "<message type %u unknown", type);
        stq_be_p(n + 8, DS_TYPE_UNKNOWN);
        ds_send(ds, DS_NACK, n, sizeof(n));
    }
    }
}

static void ds_reset(void *opaque, Sun4vLdcEndpoint *ep)
{
    Sun4vDs *ds = opaque;
    int i;

    ds->ready = false;
    for (i = 0; i < DS_NSVC; i++) {
        ds->svc[i].active = false;
        ds->svc[i].handle = 0;
    }
}

static const Sun4vLdcPeerOps ds_ops = {
    .msg = ds_msg,
    .reset = ds_reset,
};

Sun4vDs *sun4v_ds_new(Sun4vHv *hv, uint32_t ldc_id, uint32_t tx_ino,
                      uint32_t rx_ino, Sun4vVars *vars)
{
    Sun4vDs *ds = g_new0(Sun4vDs, 1);
    int i;

    ds->hv = hv;
    ds->vars = vars;
    for (i = 0; i < DS_NSVC; i++) {
        ds->svc[i] = ds_svc_template[i];
    }
    ds->ep = sun4v_ldc_add_endpoint(hv, ldc_id, tx_ino, rx_ino, &ds_ops, ds);
    if (!ds->ep) {
        g_free(ds);
        return NULL;
    }
    sun4v_ldc_allow_reliable(ds->ep);
    return ds;
}
