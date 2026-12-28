/*
 * MCP: what the MCP monitor and the lemu-mcp bridge share
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef MONITOR_MCP_COMMON_H
#define MONITOR_MCP_COMMON_H

#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define MCP_PROTOCOL_LATEST     "2025-11-25"

/*
 * The longest a tool waits in one call.  MCP clients give up on a call
 * that sends nothing for a while (Claude Code: 30 minutes for a stdio
 * server).  Calls send progress every 5 s, but only to a client that
 * asks for it, so stay under that.
 */
#define MCP_WAIT_MAX_MS         (25 * 60 * 1000)

/* JSON-RPC error codes */
#define MCP_PARSE_ERROR         -32700
#define MCP_INVALID_REQUEST     -32600
#define MCP_METHOD_NOT_FOUND    -32601
#define MCP_INVALID_PARAMS      -32602
#define MCP_UNSUPPORTED_VERSION -32022

/* The server instructions sent with the initialize reply */
extern const char mcp_instructions[];

/*
 * The hand-written 'hmp', 'qmp' and 'steps' tools.  The bridge lists
 * them too, so that an agent has them even when no VM was up when it
 * started.
 */
extern const char mcp_tool_hmp[];
extern const char mcp_tool_qmp[];
extern const char mcp_tool_steps[];

bool mcp_protocol_supported(const char *v);
QList *mcp_protocol_list(void);

/*
 * A protocol version named in params._meta, as newer, handshake-free
 * revisions of MCP send with every request.
 */
const char *mcp_meta_protocol(QDict *params);

/* Turn \r, \n, \t, \e, \\ and \xHH in @text into bytes; others stay */
GString *mcp_unescape(const char *text);

/*
 * The client side of telnet, for serial-connect and vm-wait.  It takes
 * the telnet commands out of what a server sends and answers its option
 * requests: it sends terminal type VT100, lets the server echo and
 * drop go-aheads, and takes binary both ways (RFC 856), as QEMU's own
 * telnet server asks; everything else it turns down, so the server needs
 * no reply it waits for (RFC 854).  The answer to a DO TIMING-MARK
 * needs no reply (RFC 860).
 */
#define MCP_TELNET_IAC          255
#define MCP_TELNET_DO           253
#define MCP_TELNET_BINARY       0       /* the options */
#define MCP_TELNET_TM           6       /* timing mark (RFC 860) */
#define MCP_TELNET_SB_MAX       64      /* longest subnegotiation kept */

typedef struct McpTelnetRx {
    int state;
    uint8_t cmd;                /* WILL, WONT, DO or DONT before an option */
    uint8_t sb[MCP_TELNET_SB_MAX];
    size_t sb_len;
    bool us[256];               /* options we do */
    bool him[256];              /* options the server does */
    bool commands;              /* the server sent telnet commands */
} McpTelnetRx;

/* Start over, for a new connection */
void mcp_telnet_rx_reset(McpTelnetRx *rx);

/*
 * Take the telnet commands out of the @len bytes in @buf.  The text goes
 * to @text, which has room for @len bytes; the answers for the server
 * are appended to @reply.  Returns the length of the text.
 */
size_t mcp_telnet_rx(McpTelnetRx *rx, const uint8_t *buf, size_t len,
                     uint8_t *text, GByteArray *reply);

/*
 * The folder where VMs register, for VMs and the bridge alike:
 * /tmp/lemu-$UID, or %LOCALAPPDATA%\lemu on Windows.  Free it.
 */
char *mcp_registry_dir(void);

/* Whether process @pid exists (on POSIX it may be a zombie) */
bool mcp_pid_exists(int64_t pid);

/*
 * The lemu-mcp bridge: an MCP server on stdin and stdout for all running
 * VMs.  It is its own program, and every system emulator also runs it
 * when its first option is -mcp-bridge, so the kits need no extra file.
 * @cmd is how to start the bridge, for the usage text.
 */
int lemu_mcp_main(int argc, char **argv, const char *cmd);

#endif
