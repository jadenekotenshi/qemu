/*
 * Serial ports for MCP clients (see qapi/mcp.json)
 *
 * Every chardev frontend of a device gets a tap once the machine is up,
 * so what the guest writes to its serial ports can be read back without
 * changing the command line, even behind mon:stdio.  Input goes straight
 * to the device's own read handlers, past any mux.  A telnet session
 * that serial-connect opens is a port too, with a tap of its own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "chardev/char-fe.h"
#include "chardev/char-tap.h"
#include "chardev/char.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/qdev.h"
#include "monitor/mcp-common.h"
#include "monitor/mcp.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-mcp.h"
#include "qemu/cutils.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "system/mcp-serial.h"
#include "system/mcp-telnet.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "ui/input.h"

#define SERIAL_TAP_SIZE     (1024 * 1024)
#define SERIAL_READ_MAX     16384
#define SERIAL_STALL_MS     10000
#define SERIAL_SCAN_MS      20      /* let output gather between scans */
#define SERIAL_RUN_LINES    200
#define SERIAL_RUN_BYTES    32768
#define SERIAL_LINE_LIMIT   255
#define SERIAL_PROMPT_MAX   256     /* the prompt: at most this far back */
#define SERIAL_DROP_QUIET_MS 1000   /* the prompt with no marker: so long */
#define SERIAL_QUIET_MS     100     /* before serial-run types */
#define SERIAL_QUIET_MAX_MS 2000
#define SERIAL_CONNECT_MS   15000
#define SERIAL_GREET_MS     3000    /* for the telnet server's greeting */
#define SERIAL_PROBE_MS     1000    /* for the answer to a telnet probe */

/*
 * The line serial-run types first for a command with '#' or '@', to see
 * what the tty does with them (see mcp_serial_run_probe).  As typed:
 *   echo __lemuk_@echo __lemue_\\#\\@ echo __lemuf_x#y__
 */
#define SERIAL_TTY_PROBE \
    "echo __lemuk_@echo __lemue_\\\\#\\\\@ echo __lemuf_x#y__"

typedef struct McpSerialPort {
    CharFrontend *fe;           /* the device's end; NULL for telnet */
    McpTelnet *telnet;          /* a session serial-connect opened */
    bool used;                  /* telnet: a session opened once */
    CharTap *tap;
    uint64_t mark;              /* where the last read or expect stopped */
    unsigned writes;            /* serial-writes so far */
    unsigned run_id;            /* the serial-run whose turn it is, or 0 */
    QemuInputCtx *run_ctx;      /* its context, to wake it */
    char *run_end;              /* the end it waits for, once it typed */
    unsigned run_writes;        /* serial-writes when it typed */
    char *pending;              /* end of a command serial-run left running */
    uint64_t pending_from;      /* where to look for it */
    Notifier io;                /* sees the guest's output */
    int64_t last_io_ms;         /* last input or output */
    unsigned open_resets;       /* telnet: serial_resets when it opened */
} McpSerialPort;

static GPtrArray *serial_ports;
static Notifier serial_init_done;
static unsigned serial_resets;  /* system resets so far */

static gint mcp_serial_cmp(gconstpointer a, gconstpointer b)
{
    const McpSerialPort *pa = *(McpSerialPort * const *)a;
    const McpSerialPort *pb = *(McpSerialPort * const *)b;

    return g_strcmp0(qemu_chr_tap_name(pa->tap), qemu_chr_tap_name(pb->tap));
}

static void mcp_serial_io(Notifier *n, void *data)
{
    McpSerialPort *port = container_of(n, McpSerialPort, io);

    port->last_io_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
}

static void mcp_serial_add(CharFrontend *fe)
{
    g_autofree char *name = NULL;
    McpSerialPort *port;
    int i;

    for (i = 0; serial_hd(i); i++) {
        if (serial_hd(i) == fe->chr) {
            name = g_strdup_printf("serial%d", i);
            break;
        }
    }
    if (!name) {
        name = g_strdup(fe->chr->label);
    }
    port = g_new0(McpSerialPort, 1);
    port->fe = fe;
    port->tap = qemu_chr_tap_new(name, SERIAL_TAP_SIZE);
    port->io.notify = mcp_serial_io;
    qemu_chr_tap_add_notifier(port->tap, &port->io);
    qemu_chr_fe_set_tap(fe, port->tap);
    g_ptr_array_add(serial_ports, port);
}

static int mcp_serial_scan(Object *obj, void *opaque)
{
    ObjectClass *oc;

    if (!object_dynamic_cast(obj, TYPE_DEVICE)) {
        return 0;
    }
    for (oc = object_get_class(obj);
         oc && object_class_dynamic_cast(oc, TYPE_DEVICE);
         oc = object_class_get_parent(oc)) {
        DeviceClass *dc = DEVICE_CLASS(oc);
        int i;

        for (i = 0; i < dc->props_count_; i++) {
            const Property *prop = &dc->props_[i];
            CharFrontend *fe;

            if (prop->info != &qdev_prop_chr) {
                continue;
            }
            fe = object_field_prop_ptr(obj, prop);
            if (fe->chr && !fe->tap) {
                mcp_serial_add(fe);
            }
        }
    }
    return 0;
}

static void mcp_serial_machine_done(Notifier *n, void *data)
{
    int i;

    object_child_foreach_recursive(object_get_root(), mcp_serial_scan, NULL);
    /*
     * A board can drive a serial port without a device of its own, such
     * as the hypervisor console of sun4v-ldom (qemu_chr_fe_init() on
     * serial_hd(0) in the machine): take those too.
     */
    for (i = 0; serial_hd(i); i++) {
        CharFrontend *fe = serial_hd(i)->fe;

        if (fe && !fe->tap) {
            mcp_serial_add(fe);
        }
    }
    g_ptr_array_sort(serial_ports, mcp_serial_cmp);
}

static void mcp_serial_reset(void *opaque)
{
    /* a telnet session the guest had before is gone with its stack */
    serial_resets++;
}

void mcp_serial_init(void)
{
    serial_ports = g_ptr_array_new();
    qemu_register_reset(mcp_serial_reset, NULL);
    serial_init_done.notify = mcp_serial_machine_done;
    qemu_add_machine_init_done_notifier(&serial_init_done);
}

/* "open", "connecting", or "closed" and why */
static char *mcp_serial_telnet_state(McpSerialPort *port)
{
    const char *why = mcp_telnet_reason(port->telnet);

    switch (mcp_telnet_state(port->telnet)) {
    case MCP_TELNET_OPEN:
        return g_strdup("open");
    case MCP_TELNET_CONNECTING:
        return g_strdup("connecting");
    default:
        return why ? g_strdup_printf("closed (%s)", why) : g_strdup("closed");
    }
}

/* A telnet session that is no longer open */
static bool mcp_serial_closed(McpSerialPort *port)
{
    return port->telnet &&
           mcp_telnet_state(port->telnet) == MCP_TELNET_CLOSED;
}

void mcp_serial_list(strList **tail)
{
    int i;

    for (i = 0; serial_ports && i < serial_ports->len; i++) {
        McpSerialPort *port = g_ptr_array_index(serial_ports, i);
        Chardev *chr = port->fe ? port->fe->chr : NULL;
        g_autofree char *backend = NULL;

        if (port->telnet) {
            g_autofree char *state = mcp_serial_telnet_state(port);

            backend = g_strdup_printf("telnet to %s, %s",
                                      mcp_telnet_address(port->telnet),
                                      state);
        } else if (chr) {
            backend = g_strdup_printf("%s (%s)", chr->label,
                                      object_get_typename(OBJECT(chr)));
        } else {
            backend = g_strdup("none");
        }
        QAPI_LIST_APPEND(tail, g_strdup_printf("%s: %s",
                                               qemu_chr_tap_name(port->tap),
                                               backend));
    }
}

static McpSerialPort *mcp_serial_find(const char *name, Error **errp)
{
    g_autoptr(GString) names = g_string_new(NULL);
    int i;

    name = name ? name : "serial0";
    for (i = 0; serial_ports && i < serial_ports->len; i++) {
        McpSerialPort *port = g_ptr_array_index(serial_ports, i);

        if (!strcmp(qemu_chr_tap_name(port->tap), name)) {
            return port;
        }
        g_string_append_printf(names, "%s%s", i ? ", " : "",
                               qemu_chr_tap_name(port->tap));
    }
    error_setg(errp, "no serial port '%s'; ports: %s", name,
               names->len ? names->str : "none");
    return NULL;
}

/*
 * Turn raw serial bytes into UTF-8 text.  @map[i] is the raw offset
 * (from @raw) just after text byte i, so a match can be turned back
 * into a cursor.
 */
static GString *mcp_serial_text(const uint8_t *raw, size_t len, bool strip,
                                GArray *map)
{
    GString *s = g_string_sized_new(len);
    size_t i = 0;

#define EMIT(c, next) do {                                          \
        uint32_t end_ = (next);                                     \
        g_string_append_c(s, (c));                                  \
        if (map) {                                                  \
            g_array_append_val(map, end_);                          \
        }                                                           \
    } while (0)

    while (i < len) {
        uint8_t c = raw[i];

        if (strip && c == 0x1b) {
            /* CSI: ESC [ params final; OSC: ESC ] ... BEL or ESC \ */
            size_t j = i + 1;

            if (j < len && raw[j] == '[') {
                for (j++; j < len && (raw[j] < 0x40 || raw[j] > 0x7e); j++) {
                    /* parameters */
                }
                i = MIN(j + 1, len);
            } else if (j < len && raw[j] == ']') {
                for (j++; j < len && raw[j] != 0x07 &&
                     !(raw[j] == 0x1b && j + 1 < len && raw[j + 1] == '\\');
                     j++) {
                    /* text */
                }
                i = MIN(j + (j < len && raw[j] == 0x1b ? 2 : 1), len);
            } else {
                i = MIN(j + 1, len);
            }
            continue;
        }
        if (strip && (c == '\r' || c == 0 || c == 0x7f ||
                      (c < 0x20 && c != '\n' && c != '\t' && c != '\b'))) {
            i++;
            continue;
        }
        if (c < 0x80) {
            EMIT(c, i + 1);
            i++;
        } else {
            const gchar *end;
            size_t n = MIN(len - i, 4);

            /* keep a valid UTF-8 sequence, else show U+FFFD */
            g_utf8_validate((const gchar *)raw + i, n, &end);
            n = (const uint8_t *)end - (raw + i);
            /* invalid input gives (gunichar)-1 or -2, above U+10FFFF */
            if (n && g_utf8_get_char_validated((const gchar *)raw + i, n)
                     <= 0x10ffff) {
                size_t k;

                for (k = 0; k < n; k++) {
                    EMIT(raw[i + k], i + n);
                }
                i += n;
            } else {
                EMIT(0xef, i + 1);
                EMIT(0xbf, i + 1);
                EMIT(0xbd, i + 1);
                i++;
            }
        }
    }
#undef EMIT
    return s;
}

McpSerialResult *qmp_serial_read(const char *port_name, bool has_cursor,
                                 int64_t cursor, bool has_max_bytes,
                                 int64_t max_bytes, bool has_strip_ansi,
                                 bool strip_ansi, bool has_tail, bool tail,
                                 Error **errp)
{
    McpSerialPort *port = mcp_serial_find(port_name, errp);
    g_autofree uint8_t *buf = NULL;
    g_autoptr(GString) text = NULL;
    McpSerialResult *res;
    uint64_t from, actual, start, end;
    size_t n, max;

    if (!port) {
        return NULL;
    }
    if (has_tail && tail && has_cursor) {
        error_setg(errp, "give cursor or tail, not both");
        return NULL;
    }
    max = has_max_bytes ? MIN(MAX(max_bytes, 1), SERIAL_READ_MAX) : 4096;
    from = has_cursor ? MAX(cursor, 0) : port->mark;
    qemu_chr_tap_range(port->tap, &start, &end);
    if (has_tail && tail) {
        from = MAX(start, end > max ? end - max : 0);
    }
    buf = g_malloc(max);
    n = qemu_chr_tap_read(port->tap, from, buf, max, &actual);
    text = mcp_serial_text(buf, n, has_strip_ansi ? strip_ansi : true, NULL);
    port->mark = actual + n;

    res = g_new0(McpSerialResult, 1);
    res->port = g_strdup(qemu_chr_tap_name(port->tap));
    res->start = actual;
    res->cursor = actual + n;
    if (actual > from) {
        res->has_lost = true;
        res->lost = actual - from;
    }
    res->summary = g_strdup_printf("%s: %zu bytes from %" PRIu64
                                   "%s, cursor %" PRIu64 "%s%s%s",
                                   res->port, n, actual,
                                   actual + n < end ? " (more to read)" : "",
                                   actual + n,
                                   mcp_serial_closed(port)
                                   ? "; the telnet session is closed" : "",
                                   n ? ":\n" : "", text->str);
    return res;
}

/* The input context: the MCP call's, or @local for a QMP caller */
static QemuInputCtx *mcp_serial_ctx(QemuInputCtx *local)
{
    QemuInputCtx *ctx = mcp_current_input_ctx();

    if (ctx) {
        return ctx;
    }
    qemu_input_ctx_init(local, NULL);
    return local;
}

static void coroutine_fn mcp_serial_sleep(QemuInputCtx *ctx, int64_t ms)
{
    qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME, ms * SCALE_MS);
}

/* Only a running guest reads what is typed */
static bool mcp_serial_running(Error **errp)
{
    if (!runstate_is_running()) {
        error_setg(errp, "VM is paused (state %s); resume it first",
                   RunState_str(runstate_get()));
        return false;
    }
    return true;
}

/* ... and a telnet session takes it only while it is open */
static bool mcp_serial_ready(McpSerialPort *port, Error **errp)
{
    g_autofree char *state = NULL;

    if (!mcp_serial_running(errp)) {
        return false;
    }
    if (port->telnet && mcp_telnet_state(port->telnet) != MCP_TELNET_OPEN) {
        state = mcp_serial_telnet_state(port);
        error_setg(errp, "the telnet session on %s is %s; serial-connect "
                   "opens a new one", qemu_chr_tap_name(port->tap), state);
        return false;
    }
    return true;
}

/* How many bytes @port takes now; -1 if its telnet session closed */
static int mcp_serial_room(McpSerialPort *port)
{
    CharFrontend *fe = port->fe;

    if (port->telnet) {
        return mcp_telnet_room(port->telnet);
    }
    return fe->chr_can_read ? fe->chr_can_read(fe->opaque) : 0;
}

/*
 * Type @data into @port as fast as the device takes it, or @delay ms
 * apart.  With @finish, a cancel does not stop it halfway, which would
 * leave part of a command line in the guest.
 */
static bool coroutine_fn mcp_serial_send(McpSerialPort *port,
                                         QemuInputCtx *ctx, GString *data,
                                         int64_t delay, bool finish,
                                         Error **errp)
{
    int64_t last_progress = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    size_t pos = 0;

    while (pos < data->len) {
        uint8_t *buf = (uint8_t *)data->str + pos;
        int n = mcp_serial_room(port);

        if (n < 0) {
            g_autofree char *state = mcp_serial_telnet_state(port);

            error_setg(errp, "the telnet session on %s is %s, after %zu of "
                       "%zu bytes; serial-connect opens a new one",
                       qemu_chr_tap_name(port->tap), state, pos, data->len);
            return false;
        }
        if (ctx->cancelled && !finish) {
            error_setg(errp, "cancelled after %zu of %zu bytes", pos,
                       data->len);
            return false;
        }
        if (n <= 0) {
            if (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - last_progress >
                SERIAL_STALL_MS) {
                error_setg(errp, "%s took only %zu of %zu bytes; the guest "
                           "is not reading the port",
                           qemu_chr_tap_name(port->tap), pos, data->len);
                return false;
            }
            mcp_serial_sleep(ctx, 5);
            continue;
        }
        n = delay ? 1 : MIN(n, data->len - pos);
        if (port->telnet) {
            /* the byte after: CR LF goes as it is, a lone CR as CR NUL */
            mcp_telnet_write(port->telnet, buf, n,
                             pos + n < data->len ? buf[n] : -1);
        } else {
            port->fe->chr_read(port->fe->opaque, buf, n);
        }
        pos += n;
        last_progress = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        port->last_io_ms = last_progress;
        if (delay && pos < data->len) {
            mcp_serial_sleep(ctx, delay);
        }
    }
    return true;
}

McpResult *coroutine_fn qmp_serial_write(const char *port_name,
                                         const char *text, bool has_escapes,
                                         bool escapes, bool has_char_delay_ms,
                                         int64_t char_delay_ms, Error **errp)
{
    McpSerialPort *port = mcp_serial_find(port_name, errp);
    g_auto(QemuInputCtx) local = { 0 };
    QemuInputCtx *ctx = mcp_serial_ctx(&local);
    g_autoptr(GString) data = NULL;
    McpResult *res;
    uint64_t first, end;

    if (!port || !mcp_serial_ready(port, errp)) {
        return NULL;
    }
    /*
     * Typing by hand: serial-run no longer waits for a command typed
     * before, and one that still waits gives up its turn to the next
     */
    g_clear_pointer(&port->pending, g_free);
    port->writes++;
    data = (has_escapes && !escapes) ? g_string_new(text)
                                     : mcp_unescape(text);
    /*
     * What the guest wrote before this was seen, or passed over: the next
     * serial-expect waits for the answer, not for an old prompt.
     */
    qemu_chr_tap_range(port->tap, &first, &end);
    port->mark = end;
    if (!mcp_serial_send(port, ctx, data,
                         has_char_delay_ms ? MAX(char_delay_ms, 0) : 0,
                         false, errp)) {
        return NULL;
    }

    res = g_new0(McpResult, 1);
    res->summary = g_strdup_printf("sent %zu bytes to %s; serial-expect and"
                                   " serial-read go on from cursor %" PRIu64,
                                   data->len, qemu_chr_tap_name(port->tap),
                                   end);
    return res;
}

typedef struct McpSerialWaiter {
    Notifier notifier;
    QemuInputCtx *ctx;
} McpSerialWaiter;

static void mcp_serial_wake(Notifier *n, void *data)
{
    McpSerialWaiter *w = container_of(n, McpSerialWaiter, notifier);

    qemu_co_sleep_wake(&w->ctx->sleep);
}

/* The last @max bytes of @s, cut at a UTF-8 character boundary */
static const char *mcp_serial_tail(GString *s, size_t max)
{
    const char *p = s->str;

    if (s->len > max) {
        p = g_utf8_find_next_char(s->str + s->len - max - 1, NULL);
    }
    return p ? p : "";
}

/* A port's output from some offset on, as text (see mcp_serial_text) */
typedef struct McpSerialScan {
    uint8_t *buf;
    GString *text;
    GArray *map;
    uint64_t start;             /* offset of the first byte read */
    size_t len;                 /* bytes read */
    int64_t quiet_ms;           /* stop when no output came for so long, or 0 */
    bool quiet;                 /* ... and this is why the wait ended */
} McpSerialScan;

static void mcp_serial_scan_init(McpSerialScan *s)
{
    s->buf = g_malloc(SERIAL_TAP_SIZE);
    s->text = g_string_new(NULL);
    s->map = g_array_new(false, false, sizeof(uint32_t));
    s->start = 0;
    s->len = 0;
    s->quiet_ms = 0;
    s->quiet = false;
}

static void mcp_serial_scan_free(McpSerialScan *s)
{
    g_free(s->buf);
    g_string_free(s->text, true);
    g_array_free(s->map, true);
}

/* Read everything from @from on, again */
static void mcp_serial_scan_read(McpSerialPort *port, uint64_t from,
                                 McpSerialScan *s)
{
    s->len = qemu_chr_tap_read(port->tap, from, s->buf, SERIAL_TAP_SIZE,
                               &s->start);
    g_array_set_size(s->map, 0);
    g_string_free(s->text, true);
    s->text = mcp_serial_text(s->buf, s->len, true, s->map);
}

/* The offset where text byte @pos starts */
static uint64_t mcp_serial_scan_offset(McpSerialScan *s, size_t pos)
{
    return s->start + (pos ? g_array_index(s->map, uint32_t, pos - 1) : 0);
}

typedef bool McpSerialFound(McpSerialScan *s, void *opaque);

/*
 * Scan @port's output from @from on until @found sees what it waits for,
 * the deadline passes, the call is cancelled or the telnet session
 * closes.  True if @found saw it.  With @s->quiet_ms, also until there is
 * output and no more came for that long; @s->quiet says so.
 */
static bool coroutine_fn mcp_serial_wait(McpSerialPort *port,
                                         QemuInputCtx *ctx, uint64_t from,
                                         int64_t deadline, McpSerialScan *s,
                                         McpSerialFound *found, void *opaque)
{
    McpSerialWaiter w = { .notifier.notify = mcp_serial_wake, .ctx = ctx };
    int64_t last_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    uint64_t end = from;
    bool ret = false;

    mcp_call_waits(true);
    qemu_chr_tap_add_notifier(port->tap, &w.notifier);
    for (;;) {
        int64_t now, until = deadline;

        mcp_serial_scan_read(port, from, s);
        if (found(s, opaque)) {
            ret = true;
            break;
        }
        now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        if (s->quiet_ms && s->len) {
            if (s->start + s->len != end) {
                end = s->start + s->len;
                last_ms = now;
            }
            if (now - last_ms >= s->quiet_ms) {
                s->quiet = true;
                break;
            }
            until = MIN(deadline, last_ms + s->quiet_ms);
        }
        /* a closed session sends nothing more */
        if (ctx->cancelled || now >= deadline || mcp_serial_closed(port)) {
            break;
        }
        mcp_serial_sleep(ctx, until - now);
        /* more output: let it gather before scanning it all again */
        now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        if (!ctx->cancelled && now < deadline) {
            qemu_co_sleep_ns(QEMU_CLOCK_REALTIME,
                             MIN(SERIAL_SCAN_MS, deadline - now) * SCALE_MS);
        }
    }
    qemu_chr_tap_remove_notifier(&w.notifier);
    mcp_call_waits(false);
    return ret;
}

typedef struct McpSerialExpect {
    GRegex *re;                 /* NULL: only wait for quiet */
    int me;                     /* where the match ends */
    char *match;
} McpSerialExpect;

static bool mcp_serial_expect_found(McpSerialScan *s, void *opaque)
{
    McpSerialExpect *e = opaque;
    g_autoptr(GMatchInfo) mi = NULL;

    if (!e->re || !g_regex_match(e->re, s->text->str, 0, &mi)) {
        return false;
    }
    g_match_info_fetch_pos(mi, 0, NULL, &e->me);
    e->match = g_match_info_fetch(mi, 0);
    return true;
}

McpSerialResult *coroutine_fn qmp_serial_expect(const char *port_name,
                                                const char *pattern,
                                                bool has_quiet_ms,
                                                int64_t quiet_ms,
                                                bool has_cursor,
                                                int64_t cursor,
                                                bool has_timeout_ms,
                                                int64_t timeout_ms,
                                                Error **errp)
{
    McpSerialPort *port = mcp_serial_find(port_name, errp);
    g_auto(QemuInputCtx) local = { 0 };
    QemuInputCtx *ctx = mcp_serial_ctx(&local);
    g_autofree char *nothing = NULL;
    g_autoptr(GRegex) re = NULL;
    g_autoptr(GError) gerr = NULL;
    McpSerialExpect e = { 0 };
    McpSerialScan s;
    int64_t start_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    McpSerialResult *res;
    uint64_t from;
    bool matched;

    if (!port) {
        return NULL;
    }
    if (!pattern && !has_quiet_ms) {
        error_setg(errp, "say what to wait for: a pattern, quiet-ms or both");
        return NULL;
    }
    if (has_quiet_ms && quiet_ms < 1) {
        error_setg(errp, "quiet-ms must be at least 1");
        return NULL;
    }
    if (pattern) {
        re = g_regex_new(pattern, G_REGEX_MULTILINE, 0, &gerr);
        if (!re) {
            error_setg(errp, "bad pattern: %s", gerr->message);
            return NULL;
        }
    }
    e.re = re;
    timeout_ms = MIN(has_timeout_ms ? MAX(timeout_ms, 0) : 30000,
                     mcp_wait_max_ms());
    from = has_cursor ? MAX(cursor, 0) : port->mark;

    mcp_serial_scan_init(&s);
    s.quiet_ms = has_quiet_ms ? quiet_ms : 0;
    matched = mcp_serial_wait(port, ctx, from, start_ms + timeout_ms, &s,
                              mcp_serial_expect_found, &e);
    if (ctx->cancelled) {
        g_free(e.match);
        mcp_serial_scan_free(&s);
        error_setg(errp, "cancelled");
        return NULL;
    }
    res = g_new0(McpSerialResult, 1);
    res->port = g_strdup(qemu_chr_tap_name(port->tap));
    res->start = s.start;
    if (s.start > from) {
        res->has_lost = true;
        res->lost = s.start - from;
    }
    res->has_matched = true;
    res->matched = matched || s.quiet;
    /* what did not come, for the summary */
    nothing = !has_quiet_ms ? g_strdup("no match")
        : g_strdup_printf("%sno %" PRId64 " ms of quiet",
                          pattern ? "no match and " : "", quiet_ms);
    if (matched) {
        uint64_t end_off = mcp_serial_scan_offset(&s, e.me);

        g_string_truncate(s.text, e.me);
        port->mark = end_off;
        res->cursor = end_off;
        res->match = e.match;
        res->summary = g_strdup_printf("%s: matched after %" PRId64
                                       " ms, cursor %" PRIu64 ":\n%s",
                                       res->port,
                                       qemu_clock_get_ms(QEMU_CLOCK_REALTIME)
                                       - start_ms, end_off,
                                       mcp_serial_tail(s.text, 4096));
    } else if (s.quiet) {
        port->mark = s.start + s.len;
        res->cursor = port->mark;
        res->has_quiet = true;
        res->quiet = true;
        res->summary = g_strdup_printf("%s: %squiet for %" PRId64 " ms after %"
                                       PRId64 " ms, cursor %" PRIu64 ":\n%s",
                                       res->port,
                                       pattern ? "no match, but " : "",
                                       quiet_ms,
                                       qemu_clock_get_ms(QEMU_CLOCK_REALTIME)
                                       - start_ms, port->mark,
                                       mcp_serial_tail(s.text, 4096));
    } else if (mcp_serial_closed(port)) {
        g_autofree char *state = mcp_serial_telnet_state(port);

        res->cursor = from;
        res->summary = g_strdup_printf("%s: %s, and the telnet session "
                                       "is %s; serial-connect opens a new "
                                       "one. %zu bytes since the cursor, "
                                       "ending with:\n%s",
                                       res->port, nothing, state, s.len,
                                       mcp_serial_tail(s.text, 2048));
    } else {
        /* the cursor stays, so the next call sees the same text */
        res->cursor = from;
        res->summary = g_strdup_printf("%s: %s within %" PRId64
                                       " ms; %zu bytes since the cursor, "
                                       "ending with:\n%s",
                                       res->port, nothing, timeout_ms, s.len,
                                       mcp_serial_tail(s.text, 2048));
    }
    mcp_serial_scan_free(&s);
    return res;
}

/* serial-run */

typedef struct McpSerialRun {
    McpShell shell;
    GRegex *end;                /* the end marker, or the prompt */
    const char *echo;           /* the end marker as typed, if any */
    const char *head;           /* the start of the command */
    const char *prompt;         /* the shell's prompt before the line */
    ssize_t out;                /* text offset where the output starts */
    int ms, me;                 /* where @end matched */
    char *status;               /* the exit status as printed, or "" */
    bool dropped;               /* back at the prompt with no end marker */
    bool maybe_dropped;         /* the output ends with the prompt, for now */
    McpSerialPort *port;
    unsigned turn;              /* the serial-run that waits */
    bool lost;                  /* another serial-run took the port over */
} McpSerialRun;

/*
 * The last line before @from: the shell's prompt, for a Unix shell that
 * waits at one.  NULL if that line is blank, or longer than
 * SERIAL_PROMPT_MAX.
 */
static char *mcp_serial_run_prompt(McpSerialPort *port, uint64_t from)
{
    uint64_t first, end, at, actual;
    g_autofree uint8_t *buf = NULL;
    g_autoptr(GString) text = NULL;
    const char *nl, *p;
    size_t n;

    qemu_chr_tap_range(port->tap, &first, &end);
    at = from - first > SERIAL_PROMPT_MAX ? from - SERIAL_PROMPT_MAX : first;
    if (at >= from) {
        return NULL;
    }
    buf = g_malloc(from - at);
    n = qemu_chr_tap_read(port->tap, at, buf, from - at, &actual);
    text = mcp_serial_text(buf, n, true, NULL);
    nl = strrchr(text->str, '\n');
    if (!nl && actual > first) {
        return NULL;
    }
    p = nl ? nl + 1 : text->str;
    if (!p[strspn(p, " \t")]) {
        return NULL;
    }
    return g_strdup(p);
}

/*
 * Where the output starts in the first @len bytes of @text: after the
 * echo of the typed line.  That is the line with the end marker as
 * typed; else the first line, if it shows the start of the command; else
 * (no echo) the very start.  -1 while the echo is still coming, unless
 * @final.
 */
static ssize_t mcp_serial_run_output(McpSerialRun *r, const char *text,
                                     size_t len, bool final)
{
    const char *p = r->echo ? g_strstr_len(text, len, r->echo) : NULL;
    const char *nl;

    if (p) {
        p += strlen(r->echo);
        nl = memchr(p, '\n', len - (p - text));
        return nl ? nl + 1 - text : final ? p - text : -1;
    }
    nl = memchr(text, '\n', len);
    if (!nl) {
        return final ? 0 : -1;
    }
    return g_strstr_len(text, nl - text, r->head) ? nl + 1 - text : 0;
}

static bool mcp_serial_run_found(McpSerialScan *s, void *opaque)
{
    McpSerialRun *r = opaque;
    const char *text = s->text->str;
    g_autoptr(GMatchInfo) mi = NULL;

    /* after a serial-write, the next serial-run may take the turn */
    if (r->port->run_id != r->turn) {
        r->lost = true;
        return true;
    }
    if (r->shell == MCP_SHELL_NONE) {
        /* a prompt counts only after the echo */
        r->out = mcp_serial_run_output(r, text, s->text->len, false);
        if (r->out < 0 ||
            !g_regex_match_full(r->end, text, s->text->len, r->out, 0, &mi,
                                NULL)) {
            return false;
        }
        g_match_info_fetch_pos(mi, 0, &r->ms, &r->me);
        return true;
    }
    /* the echo of the marker has no digits in it, so it cannot match */
    if (!g_regex_match(r->end, text, 0, &mi)) {
        size_t len = s->text->len, plen = r->prompt ? strlen(r->prompt) : 0;
        ssize_t out;

        /*
         * The prompt again at the end, after the echo, with no marker:
         * the shell left out the rest of the line.  The Bourne shell of
         * old Unix does that after an error in cd or another built-in.
         * Output that is still coming can end with the prompt for a
         * moment: root's "# " on a slow serial line, in the middle of a
         * file with "# " comment lines.  So it counts only once no more
         * output came for SERIAL_DROP_QUIET_MS: the wait then ends as
         * quiet, and the caller sees maybe_dropped.
         */
        r->maybe_dropped = false;
        s->quiet_ms = 0;
        if (!plen || len < plen || strcmp(text + len - plen, r->prompt)) {
            return false;
        }
        out = mcp_serial_run_output(r, text, len, false);
        if (out < 0 || len - plen < (size_t)out ||
            (len - plen > 0 && text[len - plen - 1] != '\n')) {
            return false;
        }
        r->out = out;
        r->ms = len - plen;
        r->me = len;
        r->maybe_dropped = true;
        s->quiet_ms = SERIAL_DROP_QUIET_MS;
        return false;
    }
    g_match_info_fetch_pos(mi, 0, &r->ms, &r->me);
    r->out = mcp_serial_run_output(r, text, r->ms, true);
    r->status = g_match_info_fetch(mi, 1);
    return true;
}

/*
 * Command output as a terminal shows it: a carriage return that does not
 * end a line goes back to the start of the line, and what follows
 * replaces it.  A backspace goes back one character, and what follows
 * overwrites the line from there.  Progress meters (pkg, wget, curl)
 * print one line many times that way, with either; only its last version
 * is kept.
 */
static GString *mcp_serial_run_screen(const uint8_t *raw, size_t len)
{
    g_autofree uint8_t *buf = g_malloc(len + 1);
    size_t i, n = 0, end = 0, line = 0;

    /* n: where the next character goes; end: the end of the line so far */
    for (i = 0; i < len; i++) {
        uint8_t c = raw[i];

        if (c == '\r') {
            /* before a line end it changes nothing on the screen */
            if (i + 1 < len && raw[i + 1] != '\n' && raw[i + 1] != '\r') {
                n = end = line;
            }
            continue;
        }
        if (c == '\b') {
            if (n > line) {
                n--;
            }
            continue;
        }
        if (c == '\n') {
            n = end;
        }
        buf[n++] = c;
        end = MAX(end, n);
        if (c == '\n') {
            line = n;
        }
    }
    return mcp_serial_text(buf, end, true, NULL);
}

static void mcp_serial_chomp(GString *s)
{
    while (s->len && g_ascii_isspace(s->str[s->len - 1])) {
        g_string_truncate(s, s->len - 1);
    }
}

/* Is the last character of @s escaped by an odd number of '\' before it? */
static bool mcp_serial_escaped_end(const GString *s)
{
    size_t n = 0;

    while (n + 1 < s->len && s->str[s->len - 2 - n] == '\\') {
        n++;
    }
    return n % 2;
}

/* The line to type: the command and, for a Unix shell, the end marker */
static GString *mcp_serial_run_line(const char *command, McpShell shell,
                                    const char *echo)
{
    GString *line = g_string_new(command);
    const char *sep = "; ";
    char last;

    if (shell != MCP_SHELL_NONE) {
        /* "cmd;" or "cmd &" with "; echo" after it is a syntax error */
        mcp_serial_chomp(line);
        last = line->len ? line->str[line->len - 1] : 0;
        if ((last == ';' || last == '&') && mcp_serial_escaped_end(line)) {
            /* "\;" (the end of find -exec) is a word, not the operator */
            sep = " ; ";
        } else if (last == ';') {
            g_string_truncate(line, line->len - 1);
            mcp_serial_chomp(line);
        } else if (last == '&' &&
                   (line->len < 2 || line->str[line->len - 2] != '&')) {
            sep = " ";
        }
        g_string_append_printf(line, "%secho %s", line->len ? sep : "",
                               echo);
    }
    g_string_append_c(line, '\r');
    return line;
}

/* The end marker for run @id: as typed, and the pattern for its output */
static void mcp_serial_run_marker(unsigned id, McpShell shell, char **echo,
                                  char **pattern)
{
    *echo = g_strdup_printf("__lemu%u_%s__", id,
                            shell == MCP_SHELL_CSH ? "${status}" : "$?");
    /* or what the other kind of shell makes of it */
    *pattern = g_strdup_printf("__lemu%u_(?:([0-9]+)__|%s(?=\\n))", id,
                               shell == MCP_SHELL_CSH ? "__" : "[01]");
}

/*
 * What the tty does with '#' and '@'.  Old Unix (System V, Version 7,
 * HP-UX, ...) takes them as the erase and kill keys until stty changes
 * them, and a '\' typed just before one makes it an ordinary character.
 */
typedef struct McpSerialTty {
    bool erase;                 /* '#' erases the character before it */
    bool kill;                  /* '@' erases the line before it */
    bool broken;                /* and a '\' before them does not help */
} McpSerialTty;

/*
 * Find out from the output of SERIAL_TTY_PROBE.  The '@' after
 * "__lemuk_" kills what comes before it, the "#" in "x#y" erases the
 * "x", and "\#", "\@" show whether the escape works:
 *   neither:  __lemuk_@echo __lemue_\#\@ echo __lemuf_x#y__
 *   kill:     __lemue_\#@ echo __lemuf_x#y__
 *   erase:    __lemuk_@echo __lemue_#\@ echo __lemuf_y__
 *   both:     __lemue_#@ echo __lemuf_y__
 * If the escape does not work, the "\#" loses its '\', or the "\@" kills
 * the line again and leaves only the last echo, which does no harm.
 */
static McpSerialTty mcp_serial_tty_parse(const char *out)
{
    McpSerialTty tty = { 0 };
    const char *e = strstr(out, "__lemue_");
    const char *f = strstr(out, "__lemuf_");
    g_autofree char *want = NULL;

    tty.kill = !strstr(out, "__lemuk_@echo");
    if (!e || !f) {
        /* the escaped '@' killed the line again, or worse */
        tty.broken = true;
        return tty;
    }
    tty.erase = g_str_has_prefix(f + 8, "y__");
    want = g_strdup_printf("%s%s ", tty.erase ? "#" : "\\#",
                           tty.kill ? "@" : "\\@");
    tty.broken = !g_str_has_prefix(e + 8, want) ||
                 (!tty.erase && !g_str_has_prefix(f + 8, "x#y__"));
    return tty;
}

/* @command with a '\' before each '#' and '@' that @tty would eat */
static char *mcp_serial_tty_escape(const char *command, McpSerialTty tty)
{
    GString *s = g_string_new(NULL);
    const char *p;

    for (p = command; *p; p++) {
        if ((*p == '#' && tty.erase) || (*p == '@' && tty.kill)) {
            g_string_append_c(s, '\\');
        }
        g_string_append_c(s, *p);
    }
    return g_string_free(s, false);
}

static void mcp_serial_run_pending(McpSerialPort *port, unsigned id,
                                   const char *pattern, uint64_t from);
static void coroutine_fn mcp_serial_quiet(McpSerialPort *port,
                                          QemuInputCtx *ctx, int64_t deadline);

/*
 * The serial-run whose turn it is typed a line that ends with @end,
 * when the port had seen @writes serial-writes.  A serial-write after
 * that means the caller took the terminal over.
 */
static void mcp_serial_run_typed(McpSerialPort *port, const char *end,
                                 unsigned writes)
{
    g_free(port->run_end);
    port->run_end = g_strdup(end);
    port->run_writes = writes;
}

/* A serial-write came after the line the waiting serial-run typed */
static bool mcp_serial_run_taken(McpSerialPort *port)
{
    return port->run_end && port->writes != port->run_writes;
}

/* serial-run @id is done with @port: the next may have its turn */
static void mcp_serial_run_end(McpSerialPort *port, unsigned id)
{
    if (port->run_id == id) {
        port->run_id = 0;
        port->run_ctx = NULL;
        g_clear_pointer(&port->run_end, g_free);
    }
}

/*
 * Type SERIAL_TTY_PROBE as run @id and see what the tty does with '#'
 * and '@'.  The port must be ours (port->run_id).
 */
static bool coroutine_fn mcp_serial_run_probe(McpSerialPort *port,
                                              QemuInputCtx *ctx,
                                              McpShell shell, unsigned id,
                                              int64_t deadline,
                                              int64_t char_delay_ms,
                                              McpSerialTty *tty,
                                              Error **errp)
{
    g_autofree char *echo = NULL;
    g_autofree char *pattern = NULL;
    g_autofree char *out = NULL;
    g_autoptr(GRegex) end = NULL;
    g_autoptr(GString) line = NULL;
    g_autofree char *shown = g_strdup_printf("__lemu%u_[0-9]+__", id);
    McpSerialRun r = { 0 };
    McpSerialScan s;
    uint64_t first, from;
    unsigned writes = port->writes;
    bool done;

    mcp_serial_run_marker(id, shell, &echo, &pattern);
    end = g_regex_new(pattern, G_REGEX_MULTILINE, 0, NULL);
    line = mcp_serial_run_line(SERIAL_TTY_PROBE, shell, echo);
    r.shell = shell;
    r.end = end;
    r.echo = echo;
    /* only in the echo: the output of the line has "echo __lemue_" in it */
    r.head = "echo __lemuk_";
    r.port = port;
    r.turn = port->run_id;
    qemu_chr_tap_range(port->tap, &first, &from);
    if (!mcp_serial_send(port, ctx, line, char_delay_ms, true, errp)) {
        return false;
    }
    mcp_serial_run_typed(port, shown, writes);
    mcp_serial_scan_init(&s);
    done = mcp_serial_wait(port, ctx, from, deadline, &s,
                           mcp_serial_run_found, &r) && !r.lost;
    if (done) {
        out = g_strndup(s.text->str + r.out, r.ms - r.out);
    }
    mcp_serial_scan_free(&s);
    g_free(r.status);
    if (r.lost) {
        error_setg(errp, "the shell did not answer the line typed to test "
                   "the tty for # and @, and after a serial-write another "
                   "serial-run took %s over; the command was not typed",
                   qemu_chr_tap_name(port->tap));
        return false;
    }
    if (!done) {
        mcp_serial_run_pending(port, r.turn, pattern, from);
        error_setg(errp, ctx->cancelled ? "cancelled" :
                   "the command has # or @, which old Unix ttys take as "
                   "the erase and kill keys, and the shell did not answer "
                   "the line typed to test that; the command was not "
                   "typed");
        return false;
    }
    /* the test line ended: nobody takes the port over before the next */
    g_clear_pointer(&port->run_end, g_free);
    *tty = mcp_serial_tty_parse(out);
    mcp_serial_quiet(port, ctx, deadline);
    return true;
}

/* Lines in @s, after a newline at the very end was taken off */
static int64_t mcp_serial_run_lines(GString *s)
{
    int64_t n = 1;
    size_t i;

    if (!s->len) {
        return 0;
    }
    for (i = 0; i < s->len; i++) {
        n += s->str[i] == '\n';
    }
    return n;
}

/* Cut @s, which has @n lines, to its first @max lines, or last with @tail */
static void mcp_serial_run_clip(GString *s, int64_t n, int64_t max, bool tail)
{
    size_t from = 0, to = s->len;

    if (max <= 0) {
        g_string_truncate(s, 0);
        return;
    }
    if (n > max) {
        int64_t skip = tail ? n - max : max;
        size_t i = 0;

        while (skip > 0) {
            if (s->str[i++] == '\n') {
                skip--;
            }
        }
        if (tail) {
            from = i;
        } else {
            to = i - 1;
        }
    }
    /* not too many bytes either, cut at a character boundary */
    if (to - from > SERIAL_RUN_BYTES) {
        if (tail) {
            from = to - SERIAL_RUN_BYTES;
            while (from < to && (s->str[from] & 0xc0) == 0x80) {
                from++;
            }
        } else {
            to = from + SERIAL_RUN_BYTES;
            while (to > from && (s->str[to] & 0xc0) == 0x80) {
                to--;
            }
        }
    }
    g_string_truncate(s, to);
    g_string_erase(s, 0, from);
}

/*
 * Remember the end of a command that serial-run @id leaves running,
 * for the next serial-run to wait for.  Not after a serial-write that
 * came since it was typed: the caller took the terminal over.
 */
static void mcp_serial_run_pending(McpSerialPort *port, unsigned id,
                                   const char *pattern, uint64_t from)
{
    if (port->run_id != id || mcp_serial_run_taken(port)) {
        return;
    }
    g_free(port->pending);
    port->pending = g_strdup(pattern);
    port->pending_from = from;
}

typedef struct McpSerialPendingWait {
    McpSerialExpect e;
    McpSerialPort *port;
} McpSerialPendingWait;

static bool mcp_serial_pending_found(McpSerialScan *s, void *opaque)
{
    McpSerialPendingWait *w = opaque;

    /* a serial-write in the meantime ends the wait too */
    return !w->port->pending || mcp_serial_expect_found(s, &w->e);
}

/* Wait for the end of the command that an earlier serial-run left */
static bool coroutine_fn mcp_serial_run_settle(McpSerialPort *port,
                                               QemuInputCtx *ctx,
                                               int64_t deadline,
                                               Error **errp)
{
    g_autofree char *pending = g_strdup(port->pending);
    g_autoptr(GRegex) re = g_regex_new(pending, G_REGEX_MULTILINE, 0, NULL);
    McpSerialPendingWait w = { .e.re = re, .port = port };
    McpSerialScan s;
    bool ended;

    mcp_serial_scan_init(&s);
    ended = re && mcp_serial_wait(port, ctx, port->pending_from, deadline, &s,
                                  mcp_serial_pending_found, &w);
    mcp_serial_scan_free(&s);
    g_free(w.e.match);
    if (ctx->cancelled) {
        error_setg(errp, "cancelled");
        return false;
    }
    if (!ended && mcp_serial_closed(port)) {
        g_clear_pointer(&port->pending, g_free);
        return mcp_serial_ready(port, errp);
    }
    if (!ended) {
        error_setg(errp, "the command that serial-run typed before is still "
                   "running on %s, so this command was not typed; wait for "
                   "its end with serial-expect pattern \"%s\", or stop it "
                   "with serial-write \"\\x03\" (after a serial-write, "
                   "serial-run no longer waits for it)",
                   qemu_chr_tap_name(port->tap), pending);
        return false;
    }
    g_clear_pointer(&port->pending, g_free);
    return true;
}

/*
 * Let @port go quiet: an old Unix can throw away what is typed just
 * after Ctrl-C, or while the shell still prints.
 */
static void coroutine_fn mcp_serial_quiet(McpSerialPort *port,
                                          QemuInputCtx *ctx, int64_t deadline)
{
    int64_t start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    for (;;) {
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        int64_t idle = now - port->last_io_ms;

        if (idle >= SERIAL_QUIET_MS || now - start >= SERIAL_QUIET_MAX_MS ||
            now >= deadline || ctx->cancelled) {
            return;
        }
        qemu_co_sleep_ns(QEMU_CLOCK_REALTIME,
                         (SERIAL_QUIET_MS - idle) * SCALE_MS);
    }
}

/*
 * Wait for the turn of serial-run @id on @port: until no other
 * serial-run types or waits there, a command that one left running has
 * ended, and the port is quiet.  One that waits for the end of a line
 * it typed gives up its turn when a serial-write came after that line.
 * Then the port is ours until mcp_serial_run_end().
 */
static bool coroutine_fn mcp_serial_run_turn(McpSerialPort *port,
                                             QemuInputCtx *ctx, unsigned id,
                                             int64_t deadline, Error **errp)
{
    QemuInputCtx *lost = NULL;

    while (port->run_id) {
        if (mcp_serial_run_taken(port)) {
            lost = port->run_ctx;
            break;
        }
        if (ctx->cancelled) {
            error_setg(errp, "cancelled");
            return false;
        }
        if (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) >= deadline) {
            if (port->run_end) {
                error_setg(errp, "another serial-run still waits on %s for "
                           "the end of the line it typed (pattern \"%s\"), "
                           "so this command was not typed; serial-expect "
                           "that pattern to wait for it, or take the port "
                           "over with serial-write (\"\\x03\" stops the "
                           "command): then serial-run types at once",
                           qemu_chr_tap_name(port->tap), port->run_end);
            } else {
                error_setg(errp, "another serial-run is still busy on %s, "
                           "so this command was not typed",
                           qemu_chr_tap_name(port->tap));
            }
            return false;
        }
        mcp_serial_sleep(ctx, 10);
    }
    if (!mcp_serial_ready(port, errp)) {
        return false;
    }
    port->run_id = id;
    port->run_ctx = ctx;
    port->run_writes = port->writes;
    g_clear_pointer(&port->run_end, g_free);
    if (lost) {
        /* it sees that the port is no longer its own, and returns */
        qemu_co_sleep_wake(&lost->sleep);
    }
    if (port->pending && !mcp_serial_run_settle(port, ctx, deadline, errp)) {
        mcp_serial_run_end(port, id);
        return false;
    }
    mcp_serial_quiet(port, ctx, deadline);
    return true;
}

McpSerialRunResult *coroutine_fn qmp_serial_run(const char *port_name,
                                                const char *command,
                                                bool has_shell,
                                                McpShell shell,
                                                const char *prompt,
                                                bool has_timeout_ms,
                                                int64_t timeout_ms,
                                                bool has_max_lines,
                                                int64_t max_lines,
                                                bool has_tail, bool tail,
                                                bool has_line_limit,
                                                int64_t line_limit,
                                                bool has_char_delay_ms,
                                                int64_t char_delay_ms,
                                                Error **errp)
{
    static unsigned run_seq;
    McpSerialPort *port = mcp_serial_find(port_name, errp);
    g_auto(QemuInputCtx) local = { 0 };
    QemuInputCtx *ctx = mcp_serial_ctx(&local);
    g_autoptr(GRegex) end = NULL;
    g_autoptr(GError) gerr = NULL;
    g_autoptr(GString) line = NULL;
    g_autoptr(GString) out = NULL;
    g_autoptr(GString) sum = NULL;
    g_autofree char *echo = NULL;
    g_autofree char *pattern = NULL;
    g_autofree char *head = NULL;
    g_autofree char *prompt_line = NULL;
    g_autofree char *typed = NULL;
    g_autofree char *end_pattern = NULL;
    McpSerialTty tty = { 0 };
    McpSerialRun r = { 0 };
    McpSerialScan s;
    McpSerialRunResult *res;
    int64_t start_ms, ms, lines, shown;
    uint64_t first, from;
    unsigned id = ++run_seq, writes;
    size_t full;
    bool done, closed, taken;

    if (!port) {
        return NULL;
    }
    shell = has_shell ? shell : MCP_SHELL_SH;
    if (strpbrk(command, "\r\n")) {
        error_setg(errp, "the command must be one line; join commands "
                   "with ';' or '&&'");
        return NULL;
    }
    if (shell == MCP_SHELL_NONE) {
        if (!prompt) {
            error_setg(errp, "shell \"none\" needs a prompt pattern, to see "
                       "where the output ends");
            return NULL;
        }
        pattern = g_strdup(prompt);
    } else {
        mcp_serial_run_marker(id, shell, &echo, &pattern);
    }
    end_pattern = shell == MCP_SHELL_NONE
        ? g_strdup(prompt) : g_strdup_printf("__lemu%u_[0-9]+__", id);
    end = g_regex_new(pattern, G_REGEX_MULTILINE, 0, &gerr);
    if (!end) {
        error_setg(errp, "bad prompt pattern: %s", gerr->message);
        return NULL;
    }
    line = mcp_serial_run_line(command, shell, echo);
    line_limit = has_line_limit ? line_limit : SERIAL_LINE_LIMIT;
    if (line->len > line_limit) {
        error_setg(errp, "the line is %zu bytes with the end marker, more "
                   "than line-limit %" PRId64 "; shorten it, or raise "
                   "line-limit if the guest takes longer lines",
                   line->len, line_limit);
        return NULL;
    }
    timeout_ms = MIN(has_timeout_ms ? MAX(timeout_ms, 0) : 30000,
                     mcp_wait_max_ms());
    start_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (!mcp_serial_run_turn(port, ctx, id, start_ms + timeout_ms, errp)) {
        return NULL;
    }
    if (shell != MCP_SHELL_NONE && strpbrk(command, "#@")) {
        if (!mcp_serial_run_probe(port, ctx, shell, ++run_seq,
                                  start_ms + timeout_ms,
                                  has_char_delay_ms ?
                                  MAX(char_delay_ms, 0) : 0, &tty, errp)) {
            mcp_serial_run_end(port, id);
            return NULL;
        }
        if (tty.broken) {
            mcp_serial_run_end(port, id);
            error_setg(errp, "the tty on %s takes # as its erase key or @ "
                       "as its kill key (old Unix does until stty changes "
                       "them), and a \\ before them does not help, so the "
                       "shell would get another command; it was not typed. "
                       "Run stty erase '^h' kill '^u' first",
                       qemu_chr_tap_name(port->tap));
            return NULL;
        }
        if (tty.erase || tty.kill) {
            typed = mcp_serial_tty_escape(command, tty);
            g_string_free(line, true);
            line = mcp_serial_run_line(typed, shell, echo);
            command = typed;
        }
    }
    head = g_strndup(command + strspn(command, " \t"), 8);
    r.shell = shell;
    r.end = end;
    r.echo = echo;
    r.head = head;
    r.port = port;
    r.turn = id;

    qemu_chr_tap_range(port->tap, &first, &from);
    if (shell != MCP_SHELL_NONE) {
        prompt_line = mcp_serial_run_prompt(port, from);
        r.prompt = prompt_line;
    }
    /* the whole line, even if cancelled: half a line breaks the next */
    writes = port->writes;
    if (!mcp_serial_send(port, ctx, line,
                         has_char_delay_ms ? MAX(char_delay_ms, 0) : 0,
                         true, errp)) {
        mcp_serial_run_end(port, id);
        return NULL;
    }
    mcp_serial_run_typed(port, end_pattern, writes);
    start_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    mcp_serial_scan_init(&s);
    done = mcp_serial_wait(port, ctx, from, start_ms + timeout_ms, &s,
                           mcp_serial_run_found, &r) && !r.lost;
    if (!done && !r.lost && s.quiet && r.maybe_dropped) {
        /* the prompt stayed at the end, with no marker: see found() */
        r.dropped = true;
        done = true;
    }
    ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - start_ms;
    if (ctx->cancelled) {
        /* the command runs on: the next serial-run waits for its end */
        mcp_serial_run_pending(port, id, pattern, from);
        mcp_serial_run_end(port, id);
        g_free(r.status);
        mcp_serial_scan_free(&s);
        error_setg(errp, "cancelled");
        return NULL;
    }
    if (!done) {
        r.out = mcp_serial_run_output(&r, s.text->str, s.text->len, true);
        r.ms = r.me = s.text->len;
    }
    /* the command went with the session: nothing to wait for */
    closed = !done && mcp_serial_closed(port);

    out = mcp_serial_run_screen(s.buf + (mcp_serial_scan_offset(&s, r.out) -
                                         s.start),
                                mcp_serial_scan_offset(&s, r.ms) -
                                mcp_serial_scan_offset(&s, r.out));
    if (out->len && out->str[out->len - 1] == '\n') {
        g_string_truncate(out, out->len - 1);
    }
    lines = mcp_serial_run_lines(out);
    full = out->len;
    mcp_serial_run_clip(out, lines,
                        has_max_lines ? max_lines : SERIAL_RUN_LINES,
                        has_tail && tail);
    shown = mcp_serial_run_lines(out);

    res = g_new0(McpSerialRunResult, 1);
    res->port = g_strdup(qemu_chr_tap_name(port->tap));
    res->done = done;
    res->lines = lines;
    res->start = mcp_serial_scan_offset(&s, r.out);
    if (done) {
        size_t after = r.me;

        /* past the end marker's line */
        if (shell != MCP_SHELL_NONE && s.text->str[after] == '\n') {
            after++;
        }
        res->cursor = mcp_serial_scan_offset(&s, after);
    } else if (closed) {
        res->cursor = mcp_serial_scan_offset(&s, s.text->len);
    } else {
        /* serial-expect for the end goes on from the output */
        res->cursor = res->start;
        res->end_pattern = g_strdup(end_pattern);
        mcp_serial_run_pending(port, id, pattern, res->start);
    }
    /*
     * After a serial-write the caller has the terminal: its serial-expect
     * may have gone past our output, so the cursor only moves on then.
     * Once another serial-run has the port, the cursor is its own.
     */
    taken = !r.lost && mcp_serial_run_taken(port);
    if (!r.lost) {
        port->mark = taken ? MAX(port->mark, res->cursor) : res->cursor;
    }
    mcp_serial_run_end(port, id);
    if (done && r.status && *r.status) {
        res->has_exit_status = true;
        res->exit_status = g_ascii_strtoll(r.status, NULL, 10);
    }

    sum = g_string_new(NULL);
    g_string_append_printf(sum, "%s: ", res->port);
    if (res->has_exit_status) {
        g_string_append_printf(sum, "exit status %" PRId64 " after %" PRId64
                               " ms", res->exit_status, ms);
    } else if (closed) {
        g_autofree char *state = mcp_serial_telnet_state(port);

        g_string_append_printf(sum, "the telnet session is %s after %" PRId64
                               " ms, before the command ended; "
                               "serial-connect opens a new one", state, ms);
    } else if (r.lost) {
        g_string_append_printf(sum, "still running after %" PRId64 " ms, "
                               "when another serial-run took the port over "
                               "(a serial-write came after this command was "
                               "typed); this call stopped waiting for it",
                               ms);
    } else if (!done) {
        g_string_append_printf(sum, "still running after %" PRId64 " ms",
                               ms);
    } else if (shell == MCP_SHELL_NONE) {
        g_string_append_printf(sum, "done after %" PRId64 " ms", ms);
    } else if (r.dropped) {
        g_string_append_printf(sum, "back at the prompt after %" PRId64
                               " ms, with no exit status: the shell left "
                               "out the rest of the line, the end marker "
                               "too (an old sh does that after an error "
                               "in cd or another built-in); run the rest "
                               "again on its own", ms);
    } else {
        const char *other = shell == MCP_SHELL_CSH ? "sh" : "csh";

        g_string_append_printf(sum, "done after %" PRId64 " ms, but with no "
                               "exit status: the shell looks like %s, so "
                               "use shell \"%s\"", ms, other, other);
    }
    if (lines) {
        g_string_append_printf(sum, ", %" PRId64 " line%s%s", lines,
                               lines == 1 ? "" : "s",
                               done || closed ? "" : " so far");
    } else {
        g_string_append(sum, done || closed ? ", no output"
                                            : ", no output yet");
    }
    if (out->len < full) {
        g_string_append_printf(sum, ", showing the %s %" PRId64
                               " (serial-read from cursor %" PRIu64
                               " has all)", has_tail && tail ? "last"
                               : "first", shown, res->start);
    }
    if (s.start > from) {
        g_string_append_printf(sum, "; the first %" PRIu64 " bytes are "
                               "lost, more than 1 MB came", s.start - from);
    }
    if (tty.erase || tty.kill) {
        g_string_append_printf(sum, "; the tty takes %s (stty), so lemu "
                               "typed a \\ before each",
                               tty.erase && tty.kill
                               ? "# and @ as its erase and kill keys"
                               : tty.erase ? "# as its erase key"
                               : "@ as its kill key");
    }
    if (!done && !closed && !r.lost) {
        if (taken) {
            g_string_append(sum, "; a serial-write came after it was typed, "
                            "so the next serial-run does not wait for it");
        }
        g_string_append_printf(sum, "; wait for the end with serial-expect "
                               "pattern \"%s\", or stop the command with "
                               "serial-write \"\\x03\"", res->end_pattern);
    }
    if (out->len) {
        g_string_append(sum, ":\n");
        g_string_append_len(sum, out->str, out->len);
    }
    res->summary = g_string_free(g_steal_pointer(&sum), false);
    g_free(r.status);
    mcp_serial_scan_free(&s);
    return res;
}

/* serial-connect */

/* host:port, a host (port 23), or a port on 127.0.0.1 */
static bool mcp_serial_telnet_parse(const char *address, char **host,
                                    char **tcp_port, Error **errp)
{
    g_autoptr(InetSocketAddress) inet = g_new0(InetSocketAddress, 1);
    g_autofree char *full = NULL;

    if (*address && !address[strspn(address, "0123456789")]) {
        full = g_strdup_printf("127.0.0.1:%s", address);
    } else if (*address != '[' && !strchr(address, ':')) {
        full = g_strdup_printf("%s:23", address);
    } else {
        full = g_strdup(address);
    }
    if (!*address || inet_parse(inet, full, NULL) < 0) {
        error_setg(errp, "address \"%s\" is not host:port, a host or a port "
                   "on 127.0.0.1", address);
        return false;
    }
    *host = g_strdup(*inet->host ? inet->host : "127.0.0.1");
    *tcp_port = g_strdup(inet->port);
    return true;
}

/*
 * A session to @host:@tcp_port: an open one first, else a closed one to
 * open again.  With @closed, only a closed one.
 */
static McpSerialPort *mcp_serial_telnet_find(const char *host,
                                             const char *tcp_port,
                                             bool closed)
{
    McpSerialPort *found = NULL;
    int i;

    for (i = 0; serial_ports && i < serial_ports->len; i++) {
        McpSerialPort *port = g_ptr_array_index(serial_ports, i);

        if (!port->telnet ||
            !mcp_telnet_matches(port->telnet, host, tcp_port)) {
            continue;
        }
        if (mcp_serial_closed(port)) {
            found = found ? found : port;
        } else if (!closed) {
            return port;
        }
    }
    return found;
}

/*
 * A port for a session to @host:@tcp_port, named telnet0, telnet1, ...
 * One whose session never opened is taken first, so failed connects do
 * not pile up.
 */
static McpSerialPort *mcp_serial_telnet_add(const char *host,
                                            const char *tcp_port)
{
    g_autofree char *name = NULL;
    McpSerialPort *port;
    int i;

    for (i = 0; serial_ports && i < serial_ports->len; i++) {
        port = g_ptr_array_index(serial_ports, i);
        if (port->telnet && !port->used && mcp_serial_closed(port)) {
            mcp_telnet_set_address(port->telnet, host, tcp_port);
            return port;
        }
    }
    for (i = 0; !name || mcp_serial_find(name, NULL); i++) {
        g_free(name);
        name = g_strdup_printf("telnet%d", i);
    }
    port = g_new0(McpSerialPort, 1);
    port->tap = qemu_chr_tap_new(name, SERIAL_TAP_SIZE);
    port->telnet = mcp_telnet_new(host, tcp_port, port->tap);
    port->io.notify = mcp_serial_io;
    qemu_chr_tap_add_notifier(port->tap, &port->io);
    if (!serial_ports) {
        serial_ports = g_ptr_array_new();
    }
    g_ptr_array_add(serial_ports, port);
    g_ptr_array_sort(serial_ports, mcp_serial_cmp);
    return port;
}

/* What the session sent from the port's mark on, as text */
static GString *mcp_serial_telnet_text(McpSerialPort *port)
{
    g_autofree uint8_t *buf = g_malloc(SERIAL_READ_MAX);
    uint64_t actual;
    size_t n = qemu_chr_tap_read(port->tap, port->mark, buf, SERIAL_READ_MAX,
                                 &actual);

    return mcp_serial_text(buf, n, true, NULL);
}

static bool mcp_serial_loopback(const char *host)
{
    return g_str_has_prefix(host, "127.") || !strcmp(host, "localhost") ||
           !strcmp(host, "::1");
}

/*
 * Open @port's telnet session and wait until it is open and the
 * server's greeting has come and gone quiet.  The session's output
 * starts at the port's mark.
 */
static bool coroutine_fn mcp_serial_telnet_open(McpSerialPort *port,
                                                QemuInputCtx *ctx,
                                                const char *host,
                                                Error **errp)
{
    McpTelnet *t = port->telnet;
    McpSerialWaiter w = { .notifier.notify = mcp_serial_wake, .ctx = ctx };
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t deadline = now + SERIAL_CONNECT_MS, opened = 0, changed = 0;
    uint64_t first, end, seen;
    McpTelnetState state;

    qemu_chr_tap_range(port->tap, &first, &end);
    port->mark = seen = end;
    g_clear_pointer(&port->pending, g_free);
    port->open_resets = serial_resets;
    qemu_chr_tap_add_notifier(port->tap, &w.notifier);
    mcp_telnet_open(t);
    for (;;) {
        int64_t wake = deadline;

        state = mcp_telnet_state(t);
        now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        if (state == MCP_TELNET_CLOSED || ctx->cancelled) {
            break;
        }
        if (state == MCP_TELNET_OPEN) {
            opened = opened ? opened : now;
            qemu_chr_tap_range(port->tap, &first, &end);
            if (end != seen) {
                seen = end;
                changed = now;
            }
            wake = opened + SERIAL_GREET_MS;
            if (seen > port->mark) {
                wake = MIN(wake, changed + SERIAL_QUIET_MS * 3);
            }
        }
        if (now >= wake) {
            break;
        }
        mcp_serial_sleep(ctx, wake - now);
    }
    qemu_chr_tap_remove_notifier(&w.notifier);

    if (ctx->cancelled) {
        mcp_telnet_close(t, "cancelled while connecting");
        error_setg(errp, "cancelled");
        return false;
    }
    if (state == MCP_TELNET_CONNECTING) {
        mcp_telnet_close(t, "no answer");
        error_setg(errp, "no answer from %s within %d s",
                   mcp_telnet_address(t), SERIAL_CONNECT_MS / 1000);
        return false;
    }
    if (state == MCP_TELNET_CLOSED && opened) {
        g_autoptr(GString) text = mcp_serial_telnet_text(port);

        error_setg(errp, "%s took the connection but closed it at once%s%s; "
                   "with user networking, that is what happens while "
                   "nothing listens on the guest port", mcp_telnet_address(t),
                   text->len ? ", saying: " : "",
                   mcp_serial_tail(text, 512));
        return false;
    }
    if (state == MCP_TELNET_CLOSED) {
        error_setg(errp, "cannot connect to %s: %s%s", mcp_telnet_address(t),
                   mcp_telnet_reason(t),
                   mcp_serial_loopback(host)
                   ? "; with user networking, forward a host port to the "
                     "guest's telnet port first, for example with hmp "
                     "\"hostfwd_add tcp:127.0.0.1:2323-:23\"" : "");
        return false;
    }
    return true;
}

/*
 * Whether @port's open session still works.  A host that restarted
 * forgot the connection, but nothing tells this end until it sends
 * something: then the host answers with a reset.  So send a telnet DO
 * TIMING-MARK, which telnet servers answer and QEMU's own drops, and
 * wait a little for the answer or the reset.  A server that never sent
 * a telnet command may not take one: it gets nothing.
 */
static bool coroutine_fn mcp_serial_telnet_alive(McpSerialPort *port,
                                                 QemuInputCtx *ctx)
{
    McpTelnet *t = port->telnet;
    McpSerialWaiter w = { .notifier.notify = mcp_serial_wake, .ctx = ctx };
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t deadline = now + SERIAL_PROBE_MS;
    uint64_t received = mcp_telnet_received(t);

    if (!mcp_telnet_is_telnet(t)) {
        return true;
    }
    qemu_chr_tap_add_notifier(port->tap, &w.notifier);
    mcp_telnet_probe(t);
    while (mcp_telnet_state(t) == MCP_TELNET_OPEN &&
           mcp_telnet_received(t) == received && !ctx->cancelled &&
           now < deadline) {
        mcp_serial_sleep(ctx, deadline - now);
        now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    }
    qemu_chr_tap_remove_notifier(&w.notifier);
    return mcp_telnet_state(t) == MCP_TELNET_OPEN;
}

McpSerialResult *coroutine_fn qmp_serial_connect(const char *address,
                                                 bool has_close, bool close,
                                                 bool has_q_new, bool q_new,
                                                 Error **errp)
{
    g_auto(QemuInputCtx) local = { 0 };
    QemuInputCtx *ctx = mcp_serial_ctx(&local);
    g_autofree char *host = NULL;
    g_autofree char *tcp_port = NULL;
    g_autoptr(GString) text = NULL;
    McpSerialPort *port;
    McpSerialResult *res;
    uint64_t first, end;
    const char *name;
    g_autofree char *note = NULL;

    if (has_close && close && has_q_new && q_new) {
        error_setg(errp, "give close or new, not both");
        return NULL;
    }
    if (!mcp_serial_telnet_parse(address, &host, &tcp_port, errp)) {
        return NULL;
    }
    port = mcp_serial_telnet_find(host, tcp_port, has_q_new && q_new);
    if (has_close && close) {
        if (!port || mcp_telnet_state(port->telnet) != MCP_TELNET_OPEN) {
            error_setg(errp, "no telnet session to %s is open",
                       port ? mcp_telnet_address(port->telnet) : address);
            return NULL;
        }
        mcp_telnet_close(port->telnet, "serial-connect closed it");
        g_clear_pointer(&port->pending, g_free);
        qemu_chr_tap_range(port->tap, &first, &end);
        port->mark = end;
        res = g_new0(McpSerialResult, 1);
        res->port = g_strdup(qemu_chr_tap_name(port->tap));
        res->start = res->cursor = end;
        res->summary = g_strdup_printf("%s: closed the session to %s",
                                       res->port,
                                       mcp_telnet_address(port->telnet));
        return res;
    }
    if (!mcp_serial_running(errp)) {
        return NULL;
    }
    if (!port) {
        port = mcp_serial_telnet_add(host, tcp_port);
    }
    name = qemu_chr_tap_name(port->tap);
    res = g_new0(McpSerialResult, 1);
    res->port = g_strdup(name);
    if (mcp_telnet_state(port->telnet) == MCP_TELNET_OPEN &&
        port->open_resets != serial_resets) {
        /*
         * The guest was reset since the session opened: its end is gone,
         * but with user networking nothing tells the host end. Open a new
         * one.
         */
        mcp_telnet_close(port->telnet, "the guest was reset");
        note = g_strdup("the guest was reset since the old session opened, "
                        "so it was closed and ");
    } else if (mcp_telnet_state(port->telnet) == MCP_TELNET_OPEN &&
               !mcp_serial_telnet_alive(port, ctx)) {
        note = g_strdup_printf("the old session was dead (%s), so it "
                               "was closed and ",
                               mcp_telnet_reason(port->telnet));
    }
    if (mcp_telnet_state(port->telnet) == MCP_TELNET_OPEN) {
        res->start = res->cursor = port->mark;
        res->summary = g_strdup_printf("%s: already connected to %s; the "
                                       "serial tools go on from cursor %"
                                       PRIu64 ". For a second session, "
                                       "give new: true", name,
                                       mcp_telnet_address(port->telnet),
                                       port->mark);
        return res;
    }
    if (!mcp_serial_telnet_open(port, ctx, host, errp)) {
        qapi_free_McpSerialResult(res);
        return NULL;
    }
    port->used = true;
    /* the greeting stays unread, so serial-expect finds the prompt */
    text = mcp_serial_telnet_text(port);
    res->start = res->cursor = port->mark;
    res->summary = g_strdup_printf("%s: %sconnected to %s; give port "
                                   "\"%s\" to the serial tools, which "
                                   "start at cursor %"
                                   PRIu64 "%s%s", name,
                                   note ? note : "",
                                   mcp_telnet_address(port->telnet), name,
                                   port->mark,
                                   text->len ? ". It says:\n"
                                             : ". Nothing came yet.",
                                   mcp_serial_tail(text, 2048));
    return res;
}
