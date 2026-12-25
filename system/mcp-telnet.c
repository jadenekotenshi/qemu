/*
 * Telnet sessions for MCP clients (see serial-connect in qapi/mcp.json)
 *
 * A small telnet client.  It answers the server's option requests the
 * way mcp_telnet_rx() does, which vm-wait shares.  What the server sends
 * goes into a CharTap with the telnet commands taken out, like what a
 * guest writes to a serial port.  What is typed gets IAC doubled and a
 * lone CR followed by NUL (RFC 854), until the server takes binary: then
 * a CR goes alone (RFC 856).  QEMU's -serial telnet server asks for
 * binary and passes a NUL on to the guest, where A/UX's getty takes it
 * for a break.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "io/channel-socket.h"
#include "monitor/mcp-common.h"
#include "qapi/error.h"
#include "system/mcp-telnet.h"

#define TELNET_OUT_MAX  65536   /* bytes queued for the socket */

struct McpTelnet {
    char *host, *port, *address;
    CharTap *tap;
    McpTelnetState state;
    char *reason;
    QIOChannelSocket *sioc;
    guint rd_watch, wr_watch;
    GByteArray *out;            /* waits for the socket */
    uint64_t received;
    McpTelnetRx rx;             /* the telnet commands in what came */
};

void mcp_telnet_set_address(McpTelnet *t, const char *host, const char *port)
{
    assert(t->state == MCP_TELNET_CLOSED);
    g_free(t->host);
    g_free(t->port);
    g_free(t->address);
    t->host = g_strdup(host);
    t->port = g_strdup(port);
    t->address = g_strdup_printf(strchr(host, ':') ? "[%s]:%s" : "%s:%s",
                                 host, port);
    g_clear_pointer(&t->reason, g_free);
}

McpTelnet *mcp_telnet_new(const char *host, const char *port, CharTap *tap)
{
    McpTelnet *t = g_new0(McpTelnet, 1);

    mcp_telnet_set_address(t, host, port);
    t->tap = tap;
    t->out = g_byte_array_new();
    return t;
}

const char *mcp_telnet_address(McpTelnet *t)
{
    return t->address;
}

bool mcp_telnet_matches(McpTelnet *t, const char *host, const char *port)
{
    return !strcmp(t->host, host) && !strcmp(t->port, port);
}

McpTelnetState mcp_telnet_state(McpTelnet *t)
{
    return t->state;
}

const char *mcp_telnet_reason(McpTelnet *t)
{
    return t->reason;
}

uint64_t mcp_telnet_received(McpTelnet *t)
{
    return t->received;
}

bool mcp_telnet_is_telnet(McpTelnet *t)
{
    return t->rx.commands;
}

static gboolean mcp_telnet_writable(QIOChannel *ioc, GIOCondition cond,
                                    gpointer opaque);

static void mcp_telnet_flush(McpTelnet *t)
{
    while (t->state == MCP_TELNET_OPEN && t->out->len) {
        Error *err = NULL;
        ssize_t n = qio_channel_write(QIO_CHANNEL(t->sioc),
                                      (char *)t->out->data, t->out->len,
                                      &err);

        if (n == QIO_CHANNEL_ERR_BLOCK) {
            if (!t->wr_watch) {
                t->wr_watch = qio_channel_add_watch(QIO_CHANNEL(t->sioc),
                                                    G_IO_OUT,
                                                    mcp_telnet_writable, t,
                                                    NULL);
            }
            return;
        }
        if (n < 0) {
            g_autofree char *why = g_strdup_printf("sending failed: %s",
                                                   error_get_pretty(err));

            error_free(err);
            mcp_telnet_close(t, why);
            return;
        }
        g_byte_array_remove_range(t->out, 0, n);
    }
}

static gboolean mcp_telnet_writable(QIOChannel *ioc, GIOCondition cond,
                                    gpointer opaque)
{
    McpTelnet *t = opaque;

    t->wr_watch = 0;
    mcp_telnet_flush(t);
    return G_SOURCE_REMOVE;
}

/*
 * Take the telnet commands out of what came and send their answers; the
 * rest goes to the tap
 */
static void mcp_telnet_recv(McpTelnet *t, const uint8_t *buf, size_t len)
{
    g_autofree uint8_t *text = g_malloc(len);
    size_t n = mcp_telnet_rx(&t->rx, buf, len, text, t->out);

    mcp_telnet_flush(t);
    if (n) {
        qemu_chr_tap_append(t->tap, text, n);
    } else {
        /* only telnet commands, but the server is there */
        qemu_chr_tap_notify(t->tap);
    }
}

static gboolean mcp_telnet_readable(QIOChannel *ioc, GIOCondition cond,
                                    gpointer opaque)
{
    McpTelnet *t = opaque;
    uint8_t buf[4096];
    Error *err = NULL;
    ssize_t n = qio_channel_read(ioc, (char *)buf, sizeof(buf), &err);

    if (n == QIO_CHANNEL_ERR_BLOCK) {
        return G_SOURCE_CONTINUE;
    }
    if (n <= 0) {
        g_autofree char *why = n ? g_strdup_printf("the connection failed: "
                                                   "%s", error_get_pretty(err))
                                 : g_strdup("the other end closed it");

        error_free(err);
        t->rd_watch = 0;
        mcp_telnet_close(t, why);
        return G_SOURCE_REMOVE;
    }
    t->received += n;
    mcp_telnet_recv(t, buf, n);
    if (t->state != MCP_TELNET_OPEN) {
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void mcp_telnet_connected(QIOTask *task, gpointer opaque)
{
    McpTelnet *t = opaque;
    QIOChannelSocket *sioc = QIO_CHANNEL_SOCKET(qio_task_get_source(task));
    Error *err = NULL;

    if (sioc != t->sioc) {
        return;                 /* given up on; the task drops the socket */
    }
    if (qio_task_propagate_error(task, &err)) {
        mcp_telnet_close(t, error_get_pretty(err));
        error_free(err);
        return;
    }
    qio_channel_set_blocking(QIO_CHANNEL(sioc), false, NULL);
    qio_channel_set_delay(QIO_CHANNEL(sioc), false);
    t->state = MCP_TELNET_OPEN;
    t->rd_watch = qio_channel_add_watch(QIO_CHANNEL(sioc),
                                        G_IO_IN | G_IO_HUP | G_IO_ERR,
                                        mcp_telnet_readable, t, NULL);
    qemu_chr_tap_notify(t->tap);
}

void mcp_telnet_open(McpTelnet *t)
{
    SocketAddress addr = {
        .type = SOCKET_ADDRESS_TYPE_INET,
        .u.inet.host = t->host,
        .u.inet.port = t->port,
    };

    if (t->state != MCP_TELNET_CLOSED) {
        return;
    }
    g_clear_pointer(&t->reason, g_free);
    t->state = MCP_TELNET_CONNECTING;
    t->received = 0;
    mcp_telnet_rx_reset(&t->rx);
    g_byte_array_set_size(t->out, 0);
    t->sioc = qio_channel_socket_new();
    qio_channel_set_name(QIO_CHANNEL(t->sioc), "mcp-telnet");
    qio_channel_socket_connect_async(t->sioc, &addr, mcp_telnet_connected, t,
                                     NULL, NULL);
}

void mcp_telnet_close(McpTelnet *t, const char *reason)
{
    if (t->state == MCP_TELNET_CLOSED) {
        return;
    }
    g_free(t->reason);
    t->reason = g_strdup(reason);
    if (t->rd_watch) {
        g_source_remove(t->rd_watch);
        t->rd_watch = 0;
    }
    if (t->wr_watch) {
        g_source_remove(t->wr_watch);
        t->wr_watch = 0;
    }
    if (t->state == MCP_TELNET_OPEN) {
        qio_channel_close(QIO_CHANNEL(t->sioc), NULL);
    }
    /* while connecting, the task keeps the socket until it is done */
    g_clear_pointer(&t->sioc, object_unref);
    t->state = MCP_TELNET_CLOSED;
    qemu_chr_tap_notify(t->tap);
}

void mcp_telnet_probe(McpTelnet *t)
{
    static const uint8_t do_tm[] = {
        MCP_TELNET_IAC, MCP_TELNET_DO, MCP_TELNET_TM
    };

    if (t->state == MCP_TELNET_OPEN) {
        g_byte_array_append(t->out, do_tm, sizeof(do_tm));
        mcp_telnet_flush(t);
    }
}

int mcp_telnet_room(McpTelnet *t)
{
    switch (t->state) {
    case MCP_TELNET_OPEN:
        /* a typed byte can take two on the wire */
        return t->out->len < TELNET_OUT_MAX
            ? (TELNET_OUT_MAX - t->out->len) / 2 : 0;
    case MCP_TELNET_CONNECTING:
        return 0;
    default:
        return -1;
    }
}

void mcp_telnet_write(McpTelnet *t, const uint8_t *buf, size_t len, int next)
{
    static const uint8_t nul;
    size_t i;

    for (i = 0; i < len; i++) {
        int after = i + 1 < len ? buf[i + 1] : next;

        g_byte_array_append(t->out, &buf[i], 1);
        if (buf[i] == MCP_TELNET_IAC) {
            g_byte_array_append(t->out, &buf[i], 1);
        } else if (buf[i] == '\r' && after != '\n' &&
                   !t->rx.us[MCP_TELNET_BINARY]) {
            g_byte_array_append(t->out, &nul, 1);
        }
    }
    mcp_telnet_flush(t);
}
