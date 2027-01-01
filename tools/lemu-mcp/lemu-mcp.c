/*
 * lemu-mcp: the one MCP server an agent starts for all lemu VMs
 *
 * It speaks MCP on stdin and stdout, finds the running VMs through
 * the registry in /tmp/lemu-$UID (%LOCALAPPDATA%\lemu on Windows), and
 * forwards each tool call to the VM named in its "vm" argument.  It
 * answers initialize and tools/list at once, and it never exits because
 * a VM went away.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#ifndef _WIN32
#include <glib-unix.h>
#include <netdb.h>
#endif
#ifdef CONFIG_DARWIN
#include <libproc.h>
#include <sys/proc.h>
#endif
#include "monitor/mcp-common.h"
#include "monitor/mcp-tools.h"
#include "qapi/error.h"
#include "qapi/qapi-visit-sockets.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/sockets.h"
#include "qobject/qbool.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qnull.h"
#include "qobject/qnum.h"
#include "qobject/qstring.h"

#define LINE_MAX_BYTES      (64 * 1024 * 1024)
#define TOOLS_TIMEOUT_MS    3000
#define INIT_TIMEOUT_MS     5000    /* for a VM to answer our initialize */
#define WAIT_TICK_MS        200
#define WAIT_DEFAULT_MS     30000
#define WAIT_PROGRESS_MS    5000
#define PORT_RETRY_MS       500     /* between tries */
#define PORT_SILENT_MS      5000    /* a try that hears nothing ends */
#define PORT_QUIET_MS       15000   /* a try that heard text ends this long
                                       after the last byte */
#define PORT_ANSWER_MAX     4096
#define PORT_SHOW_MAX       200

static const char bridge_instructions[] =
    "- Several VMs may be running, the user's and yours. Every tool takes"
    " vm: a VM name or PID from vm-list. You may leave it out only when"
    " exactly one VM is running and you started it.\n"
    "- After you start a VM from a shell, call vm-wait instead of a sleep"
    " loop. After a guest shutdown, vm-wait until gone before you copy its"
    " disk.\n";

static const char vm_list_tool[] =
    "{\"name\":\"vm-list\","
    "\"description\":\"List the running lemu VMs: name, PID, folder,"
    " machine, start time, whether you (the agent) started it, and"
    " whether it answers. Pass a name or PID as vm to the other"
    " tools.\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{}},"
    "\"annotations\":{\"readOnlyHint\":true,\"openWorldHint\":false}}";

static const char vm_wait_tool[] =
    "{\"name\":\"vm-wait\","
    "\"description\":\"Wait for a VM to start or end, or for a TCP port to"
    " answer, instead of a sleep or pgrep loop in a shell. until up: the"
    " VM runs and its tools answer (give the name from -name, or the"
    " PID; the PID that \\\"run.sh &\\\" gives works too when run.sh"
    " starts QEMU without exec, and the result gives QEMU's own PID);"
    " then wait for the guest with wait-screen or serial-expect."
    " With restarted, only a new process of that VM counts, so the call"
    " can begin before a restart. A VM started with -S waits before its"
    " first instruction: to catch a boot prompt that shows only for"
    " seconds, resume it with vm-power in a steps call that then waits"
    " for the prompt (wait-screen until text) and answers it."
    " until gone: its QEMU process has ended and closed its disks, for"
    " example after a guest shutdown. until port: a TCP port on this"
    " host sends an answer, such as a port that hostfwd forwards to the"
    " guest; for a server that waits for the client to talk first (rsh,"
    " http), give send. It connects from a source port below 1024 when"
    " this host allows it, as rshd wants. A telnet server (it sends"
    " telnet options, at once or after a greeting as SVR4 telnetd does)"
    " gets its options answered as serial-connect does"
    " (terminal type VT100), so that it goes on to its banner; expect"
    " then matches the text that follows, without the telnet commands,"
    " such as a login prompt. A try that hears nothing for 5 s ends and"
    " the next begins; once the server talks, its try waits for the rest"
    " until 15 s pass without a byte, as a busy guest's login prompt may"
    " come late.\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
    "\"vm\":{\"type\":\"string\",\"description\":\"until up and gone: the"
    " VM, a name or PID\"},"
    "\"until\":{\"type\":\"string\",\"enum\":[\"up\",\"gone\",\"port\"],"
    "\"description\":\"what to wait for (default: up)\"},"
    "\"restarted\":{\"type\":\"boolean\",\"description\":\"until up: wait"
    " for a new process of the VM, with another PID than it had when the"
    " call began, as after a restart; give its name (default: false)\"},"
    "\"port\":{\"type\":\"integer\",\"description\":\"until port: the TCP"
    " port\"},"
    "\"host\":{\"type\":\"string\",\"description\":\"until port: the host"
    " (default: 127.0.0.1)\"},"
    "\"send\":{\"type\":\"string\",\"description\":\"until port: what to"
    " send once connected; \\\\r, \\\\n, \\\\t, \\\\\\\\ and \\\\xHH are"
    " escapes\"},"
    "\"expect\":{\"type\":\"string\",\"description\":\"until port: a"
    " regular expression that the answer must match; from a telnet"
    " server, the text after its options (default: any answer)\"},"
    "\"timeout-ms\":{\"type\":\"integer\",\"description\":\"give up after"
    " this long, at most 1500000, 25 minutes (default: 30000)\"}}},"
    "\"annotations\":{\"destructiveHint\":false,\"openWorldHint\":true}}";

/*
 * A VM's MCP socket takes one client at a time; the kernel holds the
 * next one until that client leaves, and then the VM takes it
 */
#define ONE_CLIENT \
    "a VM takes one MCP client at a time, and another one may have it" \
    " (another session's lemu-mcp, or a script on its socket)"

static const char vm_arg_schema[] =
    "{\"type\":\"string\","
    "\"description\":\"the VM: a name or PID from vm-list (needed when"
    " more than one VM is running)\"}";

typedef enum CallKind {
    CALL_CLIENT,                /* a tools/call from the client */
    CALL_INIT,                  /* our initialize */
    CALL_TOOLS,                 /* our tools/list */
} CallKind;

typedef struct Call {
    CallKind kind;
    int64_t vm_id;
    QObject *client_id;         /* CALL_CLIENT: the client's request id */
    char *tool;                 /* CALL_CLIENT: the tool's name */
    char *line;                 /* the request, until it is sent */
} Call;

typedef struct Vm {
    int pid;
    char *name;
    char *endpoint;             /* "unix:PATH" or "tcp:HOST:PORT" */
    char *cwd;
    char *machine;
    char *started;
    char *session;
    bool by_agent;
    bool seen;                  /* in the latest registry scan */

    int fd;                     /* -1 when not connected */
    guint watch;
    guint init_timer;           /* until our initialize is answered */
    bool used;                  /* for a call or a vm-wait, not to look */
    GString *in;
    bool ready;                 /* our initialize was answered */
    int64_t next_id;
    GHashTable *calls;          /* vm_id -> Call, sent or waiting */
    GQueue waiting;             /* vm_ids to send once ready */
} Vm;

static GHashTable *vms;         /* pid -> Vm */
static char *registry_dir;
static const char *my_session;
static GString *client_in;
static GMainLoop *loop;
static bool client_initialized;
static QList *tools_cache;

/* A tools/list waiting for the first VM's answer */
static QObject *tools_client_id;
static guint tools_timer;

static bool write_all(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = write(fd, buf, len);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        buf += n;
        len -= n;
    }
    return true;
}

/*
 * Sockets: on Windows they are not C runtime files, so read() and
 * write() don't work on them, and GLib cannot watch them as fds.
 */
typedef gboolean (*FdFunc)(int fd, GIOCondition cond, gpointer opaque);

#ifdef _WIN32

/*
 * A watch on a socket, from WSAEventSelect.  Its events are edge
 * triggered: FD_READ comes again after a recv() that left data, but
 * FD_CLOSE comes once, so after it the watch fires until it is
 * removed.  A watch for G_IO_IN also fires once at the start, in case
 * the data or the close came before the watch.
 */
typedef struct SockSource {
    GSource source;
    GPollFD pfd;                /* the event */
    int fd;
    GIOCondition cond;
    FdFunc func;
    gpointer opaque;
    bool kick;                  /* fire once without an event */
    bool closed;                /* FD_CLOSE came */
} SockSource;

/* Why the last connect on a watched socket failed, as an errno */
static int sock_connect_errno;

/* Note the WSA error code @wsa of a connect as an errno */
static void sock_connect_failed(int wsa)
{
    switch (wsa) {
    case WSAECONNREFUSED:
        sock_connect_errno = ECONNREFUSED;
        break;
    case WSAETIMEDOUT:
        sock_connect_errno = ETIMEDOUT;
        break;
    case WSAENETUNREACH:
        sock_connect_errno = ENETUNREACH;
        break;
    case WSAEHOSTUNREACH:
        sock_connect_errno = EHOSTUNREACH;
        break;
    default:
        sock_connect_errno = EIO;
        break;
    }
}

static gboolean sock_prepare(GSource *source, gint *timeout)
{
    SockSource *ss = (SockSource *)source;

    *timeout = -1;
    return ss->kick || ss->closed;
}

static gboolean sock_check(GSource *source)
{
    SockSource *ss = (SockSource *)source;

    return ss->kick || ss->closed || ss->pfd.revents;
}

static gboolean sock_dispatch(GSource *source, GSourceFunc unused,
                              gpointer unused2)
{
    SockSource *ss = (SockSource *)source;
    WSANETWORKEVENTS ne = { 0 };
    GIOCondition cond = ss->kick ? G_IO_IN : 0;

    ss->kick = false;
    ss->pfd.revents = 0;
    sock_connect_errno = 0;
    if (WSAEnumNetworkEvents((SOCKET)_get_osfhandle(ss->fd),
                             (WSAEVENT)ss->pfd.fd, &ne)) {
        cond |= G_IO_ERR;
    }
    if (ne.lNetworkEvents & FD_READ) {
        cond |= G_IO_IN;
    }
    if (ne.lNetworkEvents & FD_WRITE) {
        cond |= G_IO_OUT;
    }
    if (ne.lNetworkEvents & FD_CONNECT) {
        int err = ne.iErrorCode[FD_CONNECT_BIT];

        if (err) {
            sock_connect_failed(err);
            cond |= G_IO_ERR;
        } else {
            cond |= G_IO_OUT;
        }
    }
    if (ne.lNetworkEvents & FD_CLOSE) {
        ss->closed = true;
    }
    if (ss->closed) {
        cond |= G_IO_IN | G_IO_HUP;
    }
    cond &= ss->cond | G_IO_HUP | G_IO_ERR;
    if (!cond) {
        return G_SOURCE_CONTINUE;
    }
    return ss->func(ss->fd, cond, ss->opaque);
}

static void sock_finalize(GSource *source)
{
    /*
     * Not WSAEventSelect(NULL): a new watch may have taken the socket,
     * and the socket may be closed already
     */
    WSACloseEvent((WSAEVENT)((SockSource *)source)->pfd.fd);
}

static GSourceFuncs sock_source_funcs = {
    .prepare = sock_prepare,
    .check = sock_check,
    .dispatch = sock_dispatch,
    .finalize = sock_finalize,
};

static guint sock_watch(int fd, GIOCondition cond, FdFunc func,
                        gpointer opaque)
{
    SockSource *ss = (SockSource *)g_source_new(&sock_source_funcs,
                                                sizeof(SockSource));
    WSAEVENT ev = WSACreateEvent();
    long events = FD_CLOSE;
    guint id;

    if (cond & G_IO_IN) {
        events |= FD_READ;
    }
    if (cond & G_IO_OUT) {
        events |= FD_WRITE | FD_CONNECT;
    }
    ss->fd = fd;
    ss->cond = cond;
    ss->func = func;
    ss->opaque = opaque;
    ss->kick = cond & G_IO_IN;
    ss->pfd.fd = (gintptr)ev;
    ss->pfd.events = G_IO_IN;
    g_source_add_poll(&ss->source, &ss->pfd);
    qemu_socket_select_nofail(fd, ev, events);
    id = g_source_attach(&ss->source, NULL);
    g_source_unref(&ss->source);
    return id;
}

static ssize_t sock_read(int fd, void *buf, size_t len)
{
    return recv(fd, buf, len, 0);
}

/* A watched socket does not block: wait until it takes more */
static bool sock_write_all(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = send(fd, buf, len, 0);

        if (n < 0) {
            if (errno == EAGAIN) {
                fd_set set;

                FD_ZERO(&set);
                FD_SET((SOCKET)_get_osfhandle(fd), &set);
                select(0, NULL, &set, NULL, NULL);
                continue;
            }
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        buf += n;
        len -= n;
    }
    return true;
}

#else

static guint sock_watch(int fd, GIOCondition cond, FdFunc func,
                        gpointer opaque)
{
    return g_unix_fd_add(fd, cond, func, opaque);
}

static ssize_t sock_read(int fd, void *buf, size_t len)
{
    return read(fd, buf, len);
}

static bool sock_write_all(int fd, const char *buf, size_t len)
{
    return write_all(fd, buf, len);
}

#endif

static char *message_line(QDict *msg)
{
    GString *json = qobject_to_json(QOBJECT(msg));

    g_string_append_c(json, '\n');
    return g_string_free(json, false);
}

/* The client */

static void client_send(QDict *msg)
{
    g_autofree char *line = message_line(msg);

    if (!write_all(STDOUT_FILENO, line, strlen(line))) {
        /* the client is gone; nothing left to do */
        g_main_loop_quit(loop);
    }
}

static QDict *client_message(QObject *id)
{
    QDict *msg = qdict_new();

    qdict_put_str(msg, "jsonrpc", "2.0");
    qdict_put_obj(msg, "id", id ? qobject_ref(id) : QOBJECT(qnull()));
    return msg;
}

static void client_reply(QObject *id, QObject *result)
{
    g_autoptr(QDict) msg = client_message(id);

    qdict_put_obj(msg, "result", result);
    client_send(msg);
}

static void client_reply_error(QObject *id, int code, const char *text,
                               QObject *data)
{
    g_autoptr(QDict) msg = client_message(id);
    QDict *err = qdict_new();

    qdict_put_int(err, "code", code);
    qdict_put_str(err, "message", text);
    if (data) {
        qdict_put_obj(err, "data", data);
    }
    qdict_put(msg, "error", err);
    client_send(msg);
}

static QDict *text_block(const char *text)
{
    QDict *block = qdict_new();

    qdict_put_str(block, "type", "text");
    qdict_put_str(block, "text", text);
    return block;
}

static void client_tool_result(QObject *id, const char *text, QObject *json,
                               bool is_error)
{
    QDict *result = qdict_new();
    QList *content = qlist_new();

    qlist_append(content, text_block(text));
    if (json) {
        GString *s = qobject_to_json(json);

        qlist_append(content, text_block(s->str));
        g_string_free(s, true);
        qobject_unref(json);
    }
    qdict_put(result, "content", content);
    qdict_put_bool(result, "isError", is_error);
    client_reply(id, QOBJECT(result));
}

/* The registry */

static void call_free(gpointer p)
{
    Call *call = p;

    qobject_unref(call->client_id);
    g_free(call->tool);
    g_free(call->line);
    g_free(call);
}

static Vm *vm_new(int pid)
{
    Vm *vm = g_new0(Vm, 1);

    vm->pid = pid;
    vm->fd = -1;
    vm->in = g_string_new(NULL);
    vm->next_id = 1;
    vm->calls = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL,
                                      call_free);
    g_queue_init(&vm->waiting);
    return vm;
}

static void tools_answer(QList *list);

static void vm_disconnect(Vm *vm, const char *why)
{
    GHashTableIter iter;
    Call *call;

    if (vm->fd >= 0) {
        if (vm->watch) {
            g_source_remove(vm->watch);
            vm->watch = 0;
        }
        close(vm->fd);
        vm->fd = -1;
        g_string_truncate(vm->in, 0);
        if (why) {
            error_report("VM %s (pid %d): %s", vm->name, vm->pid, why);
        }
    }
    if (vm->init_timer) {
        g_source_remove(vm->init_timer);
        vm->init_timer = 0;
    }
    vm->ready = false;
    vm->used = false;

    g_hash_table_iter_init(&iter, vm->calls);
    while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&call)) {
        if (call->kind == CALL_CLIENT && call->line) {
            /* still waiting for our initialize to be answered */
            g_autofree char *text = g_strdup_printf(
                "could not use VM %s (pid %d)%s%s; the call did not run."
                " Check with vm-list.", vm->name, vm->pid,
                why ? ": " : "", why ? why : "");

            client_tool_result(call->client_id, text, NULL, true);
        } else if (call->kind == CALL_CLIENT) {
            g_autofree char *text = g_strdup_printf(
                "lost the connection to VM %s (pid %d)%s%s; the call may or"
                " may not have run. Check with vm-list.", vm->name, vm->pid,
                why ? ": " : "", why ? why : "");

            client_tool_result(call->client_id, text, NULL, true);
        } else if (call->kind == CALL_TOOLS) {
            tools_answer(NULL);
        }
    }
    g_hash_table_remove_all(vm->calls);
    g_queue_clear(&vm->waiting);
}

static void vm_free(gpointer p)
{
    Vm *vm = p;

    vm_disconnect(vm, NULL);
    g_hash_table_destroy(vm->calls);
    g_string_free(vm->in, true);
    g_free(vm->name);
    g_free(vm->endpoint);
    g_free(vm->cwd);
    g_free(vm->machine);
    g_free(vm->started);
    g_free(vm->session);
    g_free(vm);
}

static void set_str(char **field, const char *value)
{
    g_free(*field);
    *field = g_strdup(value ? value : "");
}

/* Where to reach the VM: its default socket, else an explicit -mcp */
static char *registry_endpoint(QDict *d)
{
    const char *sock = qdict_get_try_str(d, "socket");
    QDict *endpoints = qdict_get_qdict(d, "endpoints");
    QList *mcp = endpoints ? qdict_get_qlist(endpoints, "mcp") : NULL;
    const QListEntry *e;

    if (sock) {
        return g_strdup_printf("unix:%s", sock);
    }
    QLIST_FOREACH_ENTRY(mcp, e) {
        QString *s = qobject_to(QString, qlist_entry_obj(e));
        const char *spec = s ? qstring_get_str(s) : "";

        if (g_str_has_prefix(spec, "unix:") || g_str_has_prefix(spec, "tcp:")) {
            return g_strndup(spec, strcspn(spec, ","));
        }
    }
    return NULL;
}

#ifdef _WIN32

static bool registry_dir_ok(void)
{
    if (!g_file_test(registry_dir, G_FILE_TEST_EXISTS)) {
        return false;           /* no VM has run yet */
    }
    if (g_file_test(registry_dir, G_FILE_TEST_IS_SYMLINK) ||
        !g_file_test(registry_dir, G_FILE_TEST_IS_DIR)) {
        error_report("%s is not a folder; ignoring it", registry_dir);
        return false;
    }
    return true;
}

#else

static bool registry_dir_ok(void)
{
    struct stat st;

    if (lstat(registry_dir, &st) < 0) {
        return false;           /* no VM has run yet */
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 077)) {
        error_report("%s is not a private directory of this user; ignoring"
                     " it", registry_dir);
        return false;
    }
    return true;
}

#endif

static void registry_read_one(int pid, const char *path)
{
    g_autofree char *text = NULL;
    g_autoptr(QDict) d = NULL;
    Vm *vm;
    char *endpoint;

    if (!mcp_pid_exists(pid)) {
        return;                 /* stale; QEMU removes these */
    }
    if (!g_file_get_contents(path, &text, NULL, NULL)) {
        return;
    }
    d = qobject_to(QDict, qobject_from_json(text, NULL));
    if (!d) {
        return;
    }
    endpoint = registry_endpoint(d);
    if (!endpoint) {
        return;
    }

    vm = g_hash_table_lookup(vms, GINT_TO_POINTER(pid));
    if (!vm) {
        vm = vm_new(pid);
        g_hash_table_insert(vms, GINT_TO_POINTER(pid), vm);
    }
    if (vm->endpoint && strcmp(vm->endpoint, endpoint)) {
        vm_disconnect(vm, "its endpoint changed");
    }
    g_free(vm->endpoint);
    vm->endpoint = endpoint;
    set_str(&vm->name, qdict_get_try_str(d, "name"));
    set_str(&vm->cwd, qdict_get_try_str(d, "cwd"));
    set_str(&vm->machine, qdict_get_try_str(d, "machine"));
    set_str(&vm->started, qdict_get_try_str(d, "started"));
    set_str(&vm->session, qdict_get_try_str(d, "session"));
    vm->by_agent = qdict_get_try_bool(d, "by-agent", false);
    vm->seen = true;
}

static gint vm_compare(gconstpointer a, gconstpointer b)
{
    const Vm *x = *(Vm *const *)a, *y = *(Vm *const *)b;
    int c = strcmp(x->started, y->started);

    return c ? c : x->pid - y->pid;
}

/* Read the registry; returns the VMs, oldest first */
static GPtrArray *registry_scan(void)
{
    GPtrArray *list = g_ptr_array_new();
    GHashTableIter iter;
    GDir *dir;
    const char *file;
    Vm *vm;

    g_hash_table_iter_init(&iter, vms);
    while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&vm)) {
        vm->seen = false;
    }

    dir = registry_dir_ok() ? g_dir_open(registry_dir, 0, NULL) : NULL;
    while (dir && (file = g_dir_read_name(dir))) {
        g_autofree char *path = NULL;
        const char *end;
        int pid;

        if (qemu_strtoi(file, &end, 10, &pid) < 0 || pid <= 0 ||
            strcmp(end, ".json")) {
            continue;
        }
        path = g_build_filename(registry_dir, file, NULL);
        registry_read_one(pid, path);
    }
    if (dir) {
        g_dir_close(dir);
    }

    g_hash_table_iter_init(&iter, vms);
    while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&vm)) {
        if (!vm->seen) {
            g_hash_table_iter_remove(&iter);
        } else {
            g_ptr_array_add(list, vm);
        }
    }
    g_ptr_array_sort(list, vm_compare);
    return list;
}

/* VM connections */

static bool vm_write(Vm *vm, const char *line)
{
    if (!sock_write_all(vm->fd, line, strlen(line))) {
        g_autofree char *why = g_strdup_printf("write failed: %s",
                                               strerror(errno));

        vm_disconnect(vm, why);
        return false;
    }
    return true;
}

/* Send @msg as a request; it waits until our initialize is answered */
static void vm_request(Vm *vm, CallKind kind, QObject *client_id,
                       QDict *msg)
{
    Call *call = g_new0(Call, 1);

    call->kind = kind;
    call->vm_id = vm->next_id++;
    call->client_id = client_id ? qobject_ref(client_id) : NULL;
    if (kind == CALL_CLIENT) {
        QDict *params = qdict_get_qdict(msg, "params");

        call->tool = g_strdup(params ? qdict_get_try_str(params, "name")
                                     : NULL);
    }
    qdict_del(msg, "id");
    qdict_put_int(msg, "id", call->vm_id);
    call->line = message_line(msg);
    g_hash_table_insert(vm->calls, &call->vm_id, call);
    if (kind == CALL_CLIENT) {
        vm->used = true;
    }

    if (vm->ready || kind == CALL_INIT) {
        g_autofree char *line = g_steal_pointer(&call->line);

        vm_write(vm, line);
    } else {
        g_queue_push_tail(&vm->waiting, GINT_TO_POINTER(call->vm_id));
    }
}

static QDict *request(const char *method, QDict *params)
{
    QDict *msg = qdict_new();

    qdict_put_str(msg, "jsonrpc", "2.0");
    qdict_put_str(msg, "method", method);
    if (params) {
        qdict_put(msg, "params", params);
    }
    return msg;
}

static void vm_ready(Vm *vm)
{
    g_autoptr(QDict) note = request("notifications/initialized", NULL);
    g_autofree char *line = message_line(note);

    vm->ready = true;
    if (!vm_write(vm, line)) {
        return;
    }
    while (vm->fd >= 0 && !g_queue_is_empty(&vm->waiting)) {
        int64_t id = GPOINTER_TO_INT(g_queue_pop_head(&vm->waiting));
        Call *call = g_hash_table_lookup(vm->calls, &id);
        g_autofree char *send = call ? g_steal_pointer(&call->line) : NULL;

        if (send) {
            vm_write(vm, send);
        }
    }
}

static QList *tools_from_vm(QDict *result);

/* The definition of @tool in this bridge's own tool list, or NULL */
static QDict *tool_own(const char *tool)
{
    static const char *const extra[] = {
        mcp_tool_hmp, mcp_tool_qmp, mcp_tool_steps,
    };
    const McpToolDef *t;
    int i;

    for (t = mcp_tools; tool && t->name; t++) {
        if (!strcmp(t->name, tool)) {
            return qobject_to(QDict, qobject_from_json(t->json,
                                                       &error_abort));
        }
    }
    for (i = 0; tool && i < ARRAY_SIZE(extra); i++) {
        QDict *d = qobject_to(QDict, qobject_from_json(extra[i],
                                                       &error_abort));

        if (!g_strcmp0(qdict_get_try_str(d, "name"), tool)) {
            return d;
        }
        qobject_unref(d);
    }
    return NULL;
}

/* Does @schema have the argument @path ("then.wait" for a member)? */
static bool schema_has(QDict *schema, const char *path)
{
    g_auto(GStrv) names = g_strsplit(path, ".", -1);
    int i;

    for (i = 0; names[i]; i++) {
        QDict *props = schema ? qdict_get_qdict(schema, "properties") : NULL;

        if (!props || !qdict_haskey(props, names[i])) {
            return false;
        }
        schema = qdict_get_qdict(props, names[i]);
    }
    return true;
}

/*
 * The tool list is this bridge's own, so a VM that runs an older build
 * can lack a tool or an argument the agent was offered.  Its error then
 * reads like the agent's fault ("Parameter 'y' is unexpected"): say
 * what it is.
 */
static void vm_note_older(Vm *vm, Call *call, QDict *msg)
{
    g_autoptr(QDict) tool = tool_own(call->tool);
    QDict *result = qdict_get_qdict(msg, "result");
    QDict *err = qdict_get_qdict(msg, "error");
    QList *content = result ? qdict_get_qlist(result, "content") : NULL;
    QDict *block = content && !qlist_empty(content) ?
                   qobject_to(QDict, qlist_peek(content)) : NULL;
    const char *text = block ? qdict_get_try_str(block, "text") : NULL;
    const char *msg_text = err ? qdict_get_try_str(err, "message") : NULL;
    const char *p, *q;
    g_autofree char *arg = NULL;
    g_autofree char *note = NULL;

    if (!tool) {
        return;
    }
    if (msg_text && g_str_has_prefix(msg_text, "unknown tool")) {
        note = g_strdup_printf("%s (VM %s runs an older lemu build than"
                               " this MCP bridge, without %s: start it"
                               " with a newer lemu to use %s)", msg_text,
                               vm->name, call->tool, call->tool);
        qdict_put_str(err, "message", note);
        return;
    }
    /* the QAPI visitor's words */
    if (!text || !qdict_get_try_bool(result, "isError", false) ||
        !(p = strstr(text, "Parameter '")) ||
        !(q = strstr(p += strlen("Parameter '"), "' is unexpected"))) {
        return;
    }
    arg = g_strndup(p, q - p);
    if (!schema_has(qdict_get_qdict(tool, "inputSchema"), arg)) {
        return;                 /* not offered: the agent's own slip */
    }
    note = g_strdup_printf("%s (VM %s runs an older lemu build than this"
                           " MCP bridge: its %s has no '%s' yet, though the"
                           " tool list offers it; leave '%s' out, or start"
                           " the VM with a newer lemu)", text, vm->name,
                           call->tool, arg, arg);
    qdict_put_str(block, "text", note);
}

static void vm_response(Vm *vm, QDict *msg)
{
    QNum *num = qobject_to(QNum, qdict_get(msg, "id"));
    QDict *result = qdict_get_qdict(msg, "result");
    QDict *err = qdict_get_qdict(msg, "error");
    int64_t id;
    Call *call;

    if (!num || !qnum_get_try_int(num, &id)) {
        return;
    }
    call = g_hash_table_lookup(vm->calls, &id);
    if (!call) {
        return;                 /* cancelled, or not ours */
    }

    switch (call->kind) {
    case CALL_INIT:
        g_hash_table_remove(vm->calls, &id);
        if (vm->init_timer) {
            g_source_remove(vm->init_timer);
            vm->init_timer = 0;
        }
        if (result) {
            vm_ready(vm);
        } else {
            vm_disconnect(vm, err ? qdict_get_try_str(err, "message")
                                  : "bad initialize reply");
        }
        return;
    case CALL_TOOLS:
        tools_answer(result ? tools_from_vm(result) : NULL);
        g_hash_table_remove(vm->calls, &id);
        /* connected only for the list: leave the VM to its own client */
        if (!vm->used) {
            vm_disconnect(vm, NULL);
        }
        return;
    case CALL_CLIENT:
        vm_note_older(vm, call, msg);
        qdict_del(msg, "id");
        qdict_put_obj(msg, "id", qobject_ref(call->client_id));
        client_send(msg);
        break;
    }
    g_hash_table_remove(vm->calls, &id);
}

static void vm_message(Vm *vm, const char *line)
{
    QObject *obj = qobject_from_json(line, NULL);
    g_autoptr(QDict) msg = qobject_to(QDict, obj);

    if (!msg) {
        qobject_unref(obj);
        error_report("VM %s (pid %d) sent something that is not a JSON"
                     " object; ignored", vm->name, vm->pid);
        return;
    }
    if (!qdict_haskey(msg, "method")) {
        vm_response(vm, msg);
    } else if (!qdict_haskey(msg, "id")) {
        /* progress and other notifications go to the client as they are */
        client_send(msg);
    }
    /* lemu never sends requests */
}

static gboolean vm_readable(int fd, GIOCondition cond, gpointer opaque)
{
    Vm *vm = opaque;
    char buf[65536];
    ssize_t n;
    char *nl;

    n = sock_read(fd, buf, sizeof(buf));
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
        return G_SOURCE_CONTINUE;
    }
    if (n <= 0) {
        vm->watch = 0;
        vm_disconnect(vm, n ? strerror(errno) : "connection closed");
        return G_SOURCE_REMOVE;
    }
    g_string_append_len(vm->in, buf, n);
    while (vm->fd >= 0 && (nl = memchr(vm->in->str, '\n', vm->in->len))) {
        g_autofree char *line = g_strndup(vm->in->str, nl - vm->in->str);

        g_string_erase(vm->in, 0, nl - vm->in->str + 1);
        vm_message(vm, line);
    }
    if (vm->in->len > LINE_MAX_BYTES) {
        vm_disconnect(vm, "message too long");
    }
    return G_SOURCE_CONTINUE;
}

/*
 * A connection that waits this long for its initialize is given up, so
 * that it never takes the VM later, when the VM's client leaves
 */
static gboolean vm_init_timeout(gpointer opaque)
{
    Vm *vm = opaque;

    vm->init_timer = 0;
    vm_disconnect(vm, "it did not answer for 5 s: " ONE_CLIENT
                  ", or it is still starting");
    return G_SOURCE_REMOVE;
}

/*
 * Whether the VM's socket takes a connection, without keeping one: a
 * connection kept only to look would take the VM from its own client
 */
static bool vm_probe(Vm *vm)
{
    g_autoptr(SocketAddress) addr = NULL;
    int fd;

    if (vm->fd >= 0) {
        return true;
    }
    addr = socket_parse(vm->endpoint, NULL);
    fd = addr ? socket_connect(addr, NULL) : -1;
    if (fd < 0) {
        return false;
    }
    close(fd);
    return true;
}

static bool vm_connect(Vm *vm, Error **errp)
{
    g_autoptr(SocketAddress) addr = NULL;
    QDict *params, *caps, *info;
    int fd;

    if (vm->fd >= 0) {
        return true;
    }
    addr = socket_parse(vm->endpoint, errp);
    if (!addr) {
        return false;
    }
    fd = socket_connect(addr, errp);
    if (fd < 0) {
        return false;
    }
    vm->fd = fd;
    vm->watch = sock_watch(fd, G_IO_IN | G_IO_HUP | G_IO_ERR,
                           vm_readable, vm);

    params = qdict_new();
    caps = qdict_new();
    info = qdict_new();
    qdict_put_str(params, "protocolVersion", MCP_PROTOCOL_LATEST);
    qdict_put(params, "capabilities", caps);
    qdict_put_str(info, "name", "lemu-mcp");
    qdict_put_str(info, "version", QEMU_VERSION);
    qdict_put(params, "clientInfo", info);
    {
        g_autoptr(QDict) msg = request("initialize", params);

        vm_request(vm, CALL_INIT, NULL, msg);
    }
    if (vm->fd >= 0) {
        vm->init_timer = g_timeout_add(INIT_TIMEOUT_MS, vm_init_timeout, vm);
    }
    return vm->fd >= 0;
}

/* tools/list */

static void tool_add_vm_arg(QDict *tool)
{
    QDict *schema = qdict_get_qdict(tool, "inputSchema");
    QDict *props = schema ? qdict_get_qdict(schema, "properties") : NULL;

    if (props && !qdict_haskey(props, "vm")) {
        qdict_put_obj(props, "vm", qobject_from_json(vm_arg_schema,
                                                     &error_abort));
    }
}

static bool tools_have(QList *list, const char *name)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(list, e) {
        QDict *tool = qobject_to(QDict, qlist_entry_obj(e));

        if (tool && !g_strcmp0(qdict_get_try_str(tool, "name"), name)) {
            return true;
        }
    }
    return false;
}

/* The tools this bridge was built with */
static QList *tools_own(void)
{
    QList *list = qlist_new();
    const McpToolDef *t;

    for (t = mcp_tools; t->name; t++) {
        qlist_append_obj(list, qobject_from_json(t->json, &error_abort));
    }
    /* A VM without HMP leaves hmp out, but other VMs may have it */
    qlist_append_obj(list, qobject_from_json(mcp_tool_hmp, &error_abort));
    qlist_append_obj(list, qobject_from_json(mcp_tool_qmp, &error_abort));
    qlist_append_obj(list, qobject_from_json(mcp_tool_steps, &error_abort));
    return list;
}

/* Adds the vm argument to each tool, then vm-list and vm-wait */
static QList *tools_finish(QList *list)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(list, e) {
        QDict *tool = qobject_to(QDict, qlist_entry_obj(e));

        if (tool) {
            tool_add_vm_arg(tool);
        }
    }
    qlist_append_obj(list, qobject_from_json(vm_list_tool, &error_abort));
    qlist_append_obj(list, qobject_from_json(vm_wait_tool, &error_abort));
    return list;
}

/*
 * The bridge's own tools, then those of the first VM that it lacks, such
 * as the tools of a newer build.  Its own come first: a VM that still
 * runs an older build must not hide newer tools and options from the
 * agent for its whole session.  That VM answers them with an error.
 */
static QList *tools_from_vm(QDict *result)
{
    QList *tools = qdict_get_qlist(result, "tools");
    QList *list;
    const QListEntry *e;

    if (!tools) {
        return NULL;
    }
    list = tools_own();
    QLIST_FOREACH_ENTRY(tools, e) {
        QDict *tool = qobject_to(QDict, qlist_entry_obj(e));
        const char *name = tool ? qdict_get_try_str(tool, "name") : NULL;

        if (name && !tools_have(list, name)) {
            qlist_append(list, qobject_ref(tool));
        }
    }
    return tools_finish(list);
}

static QList *tools_builtin(void)
{
    return tools_finish(tools_own());
}

static void tools_reply(QObject *id, QList *list)
{
    QDict *result = qdict_new();

    qdict_put(result, "tools", list);
    client_reply(id, QOBJECT(result));
}

/* The first VM answered tools/list (@list), or failed or timed out */
static void tools_answer(QList *list)
{
    if (list && !tools_cache) {
        tools_cache = qlist_copy(list);
    }
    if (tools_client_id) {
        tools_reply(tools_client_id, list ? qlist_copy(list)
                                          : tools_builtin());
        qobject_unref(tools_client_id);
        tools_client_id = NULL;
        if (tools_timer) {
            g_source_remove(tools_timer);
            tools_timer = 0;
        }
    }
    qobject_unref(list);
}

static gboolean tools_timeout(gpointer opaque)
{
    tools_timer = 0;
    tools_answer(NULL);
    return G_SOURCE_REMOVE;
}

static void client_tools_list(QObject *id)
{
    g_autoptr(GPtrArray) list = NULL;
    guint i;

    if (tools_cache) {
        tools_reply(id, qlist_copy(tools_cache));
        return;
    }
    if (tools_client_id) {
        tools_reply(id, tools_builtin());
        return;
    }
    list = registry_scan();
    for (i = 0; i < list->len; i++) {
        Vm *vm = g_ptr_array_index(list, i);

        if (vm_connect(vm, NULL)) {
            g_autoptr(QDict) msg = request("tools/list", NULL);

            tools_client_id = qobject_ref(id);
            tools_timer = g_timeout_add(TOOLS_TIMEOUT_MS, tools_timeout,
                                        NULL);
            vm_request(vm, CALL_TOOLS, NULL, msg);
            return;
        }
    }
    tools_reply(id, tools_builtin());
}

/* vm-list and choosing the VM */

static QDict *vm_describe(Vm *vm, bool reachable)
{
    QDict *d = qdict_new();

    qdict_put_str(d, "name", vm->name);
    qdict_put_int(d, "pid", vm->pid);
    qdict_put_str(d, "cwd", vm->cwd);
    qdict_put_str(d, "machine", vm->machine);
    qdict_put_str(d, "started", vm->started);
    qdict_put_bool(d, "by-agent", vm->by_agent);
    if (my_session && *vm->session) {
        qdict_put_bool(d, "this-session", !strcmp(vm->session, my_session));
    }
    qdict_put_bool(d, "reachable", reachable);
    return d;
}

static void vm_line(GString *s, Vm *vm, bool reachable)
{
    g_string_append_printf(s, "\n  %s (pid %d): %s in %s, started %s%s%s",
                           vm->name, vm->pid, vm->machine, vm->cwd,
                           vm->started,
                           vm->by_agent ? ", started by an agent"
                                        : ", the user's",
                           reachable ? "" : ", not answering");
}

static void client_vm_list(QObject *id)
{
    g_autoptr(GPtrArray) list = registry_scan();
    g_autoptr(GString) s = g_string_new(NULL);
    QDict *json = qdict_new();
    QList *arr = qlist_new();
    guint i;

    g_string_printf(s, "%u VM%s running", list->len,
                    list->len == 1 ? "" : "s");
    for (i = 0; i < list->len; i++) {
        Vm *vm = g_ptr_array_index(list, i);
        bool reachable = vm_probe(vm);

        vm_line(s, vm, reachable);
        qlist_append(arr, vm_describe(vm, reachable));
    }
    qdict_put(json, "vms", arr);
    client_tool_result(id, s->str, QOBJECT(json), false);
}

/* The parent of process @pid, or -1 */
static int64_t pid_parent(int64_t pid)
{
#ifdef CONFIG_DARWIN
    struct proc_bsdinfo bi;

    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) ==
        sizeof(bi)) {
        return bi.pbi_ppid;
    }
#elif defined(CONFIG_LINUX)
    g_autofree char *path = g_strdup_printf("/proc/%" PRId64 "/stat", pid);
    g_autofree char *stat = NULL;
    const char *p = NULL;
    int64_t ppid;

    /* "pid (name) S ppid ...": the parent follows the state */
    if (g_file_get_contents(path, &stat, NULL, NULL)) {
        p = strrchr(stat, ')');
    }
    if (p && p[1] == ' ' && p[2] && p[3] == ' ' &&
        qemu_strtoi64(p + 4, NULL, 10, &ppid) == 0) {
        return ppid;
    }
#endif
    return -1;
}

/*
 * The VMs of @list that @pid names: the one with that PID, or else those
 * that process @pid started, up to three levels down, as a script does
 * that runs QEMU without exec (the PID that "cmd &" gives is the shell's).
 * Sets *@child when they are its children.
 */
static GPtrArray *vms_of_pid(GPtrArray *list, int64_t pid, bool *child)
{
    GPtrArray *found = g_ptr_array_new();
    guint i;

    *child = false;
    for (i = 0; i < list->len; i++) {
        Vm *vm = g_ptr_array_index(list, i);

        if (vm->pid == pid) {
            g_ptr_array_add(found, vm);
        }
    }
    if (found->len || pid <= 1) {
        return found;
    }
    for (i = 0; i < list->len; i++) {
        Vm *vm = g_ptr_array_index(list, i);
        int64_t p = vm->pid;
        int up;

        for (up = 0; up < 3 && p > 1; up++) {
            p = pid_parent(p);
            if (p == pid) {
                g_ptr_array_add(found, vm);
                break;
            }
        }
    }
    *child = found->len > 0;
    return found;
}

static void vm_choice_error(QObject *id, GPtrArray *list, const char *why)
{
    g_autoptr(GString) s = g_string_new(why);
    guint i;

    if (list->len) {
        g_string_append(s, "\nRunning VMs:");
    }
    for (i = 0; i < list->len; i++) {
        vm_line(s, g_ptr_array_index(list, i), true);
    }
    client_tool_result(id, s->str, NULL, true);
}

/* The VM that @arg names, or the default one; NULL after an error reply */
static Vm *vm_choose(QObject *id, QObject *arg)
{
    g_autoptr(GPtrArray) list = registry_scan();
    QString *qs = qobject_to(QString, arg);
    QNum *qn = qobject_to(QNum, arg);
    const char *name = qs ? qstring_get_str(qs) : NULL;
    int64_t pid = -1;
    Vm *found = NULL;
    bool child = false;
    guint i, n = 0;

    if (!arg) {
        if (list->len == 0) {
            vm_choice_error(id, list, "no lemu VM is running");
            return NULL;
        }
        if (list->len > 1) {
            vm_choice_error(id, list,
                            "several VMs are running; say which with vm");
            return NULL;
        }
        found = g_ptr_array_index(list, 0);
        if (!found->by_agent) {
            vm_choice_error(id, list,
                            "the only running VM was not started by an"
                            " agent, so it is the user's; pass vm only if"
                            " the user asked you to use it");
            return NULL;
        }
        return found;
    }

    if (qn && qnum_get_try_int(qn, &pid) && pid >= 0) {
        /* a PID */
    } else if (name && *name && strspn(name, "0123456789") == strlen(name)) {
        pid = g_ascii_strtoll(name, NULL, 10);
    } else if (!name) {
        vm_choice_error(id, list, "vm must be a VM name or PID");
        return NULL;
    }

    if (pid >= 0) {
        g_autoptr(GPtrArray) of = vms_of_pid(list, pid, &child);

        n = of->len;
        found = n ? g_ptr_array_index(of, 0) : NULL;
    } else {
        for (i = 0; i < list->len; i++) {
            Vm *vm = g_ptr_array_index(list, i);

            if (!strcmp(vm->name, name)) {
                found = vm;
                n++;
            }
        }
    }
    if (n == 1) {
        return found;
    }
    {
        g_autofree char *why = n && child
            ? g_strdup_printf("process %" PRId64 " started several VMs;"
                              " use the PID of one", pid)
            : n ? g_strdup_printf("several VMs are named '%s'; use the PID",
                                  name)
            : pid >= 0 ? g_strdup_printf("no lemu VM has PID %" PRId64
                                         ", and process %" PRId64 " started"
                                         " none", pid, pid)
                       : g_strdup_printf("no lemu VM is named '%s'", name);

        vm_choice_error(id, list, why);
    }
    return NULL;
}

/* vm-wait */

typedef enum WaitUntil {
    WAIT_UP,
    WAIT_GONE,
    WAIT_PORT,
} WaitUntil;

typedef struct Wait {
    QObject *client_id;
    QObject *progress_token;
    WaitUntil until;
    int64_t start_ms;
    int64_t deadline_ms;
    int64_t next_progress_ms;
    guint timer;

    /* up and gone */
    char *label;                /* "VM 'x'", "VM x (pid N)" or "pid N" */
    char *name;                 /* up: the name asked for, or NULL */
    int64_t pid;                /* the PID, or -1 */
    bool restarted;             /* up: only a new process counts */
    int64_t old_pid;            /* restarted: the VM's PID at the start */
    char *file;                 /* gone: the VM's registry file */
    bool listed;                /* up: seen in the registry */

    /* port */
    char *target;               /* "host:port" */
    struct addrinfo *addrs;
    GString *send;
    GRegex *expect;
    int fd;                     /* the try now, or -1 */
    guint fd_watch;
    bool connected;
    bool reserved;              /* from a source port below 1024 */
    GString *answer;            /* without telnet commands */
    size_t got;                 /* bytes this try got, telnet commands too */
    bool telnet;                /* this try's server speaks telnet */
    McpTelnetRx telnet_rx;
    int tries;
    char *last;                 /* what the last try saw */
    char *heard;                /* the last answer that did not match */
    bool last_heard;            /* the last try got that answer */
    int64_t try_start_ms;
    int64_t last_rx_ms;         /* this try's last byte, or 0 */
    int64_t next_try_ms;
} Wait;

static GList *waits;

static int64_t now_ms(void)
{
    return g_get_monotonic_time() / 1000;
}

/* @pid runs, and is not a zombie that nobody has reaped yet */
static bool pid_alive(int64_t pid)
{
    if (!mcp_pid_exists(pid)) {
        return false;
    }
#ifdef CONFIG_DARWIN
    {
        struct proc_bsdinfo bi;

        if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) ==
            sizeof(bi) && bi.pbi_status == SZOMB) {
            return false;
        }
    }
#elif defined(CONFIG_LINUX)
    {
        g_autofree char *path = g_strdup_printf("/proc/%" PRId64 "/stat",
                                                pid);
        g_autofree char *stat = NULL;
        const char *p = NULL;

        /* "pid (name) S ...": the state follows the last ')' */
        if (g_file_get_contents(path, &stat, NULL, NULL)) {
            p = strrchr(stat, ')');
        }
        if (p && p[1] == ' ' && p[2] == 'Z') {
            return false;
        }
    }
#endif
    return true;
}

/* @buf as text: \r, \n, \t, \\ and \xHH for what is not printable */
static char *show_bytes(const char *buf, size_t len, size_t max)
{
    GString *s = g_string_new(NULL);
    size_t i;

    for (i = 0; i < len && s->len < max; i++) {
        unsigned char c = buf[i];

        if (c == '\r') {
            g_string_append(s, "\\r");
        } else if (c == '\n') {
            g_string_append(s, "\\n");
        } else if (c == '\t') {
            g_string_append(s, "\\t");
        } else if (c == '\\') {
            g_string_append(s, "\\\\");
        } else if (c >= 0x20 && c < 0x7f) {
            g_string_append_c(s, c);
        } else {
            g_string_append_printf(s, "\\x%02x", c);
        }
    }
    if (i < len) {
        g_string_append(s, "...");
    }
    return g_string_free(s, false);
}

static void port_close(Wait *w)
{
    if (w->fd_watch) {
        g_source_remove(w->fd_watch);
        w->fd_watch = 0;
    }
    if (w->fd >= 0) {
        close(w->fd);
        w->fd = -1;
    }
    w->connected = false;
}

static void wait_free(Wait *w)
{
    waits = g_list_remove(waits, w);
    if (w->timer) {
        g_source_remove(w->timer);
    }
    port_close(w);
    qobject_unref(w->client_id);
    qobject_unref(w->progress_token);
    g_free(w->label);
    g_free(w->name);
    g_free(w->file);
    g_free(w->target);
    if (w->addrs) {
        freeaddrinfo(w->addrs);
    }
    if (w->send) {
        g_string_free(w->send, true);
    }
    if (w->expect) {
        g_regex_unref(w->expect);
    }
    if (w->answer) {
        g_string_free(w->answer, true);
    }
    g_free(w->last);
    g_free(w->heard);
    g_free(w);
}

static double wait_secs(Wait *w)
{
    return (now_ms() - w->start_ms) / 1000.0;
}

/* Answer the call with @text and @json, and forget it */
static void wait_done(Wait *w, bool done, const char *text, QDict *json)
{
    if (!json) {
        json = qdict_new();
    }
    qdict_put_bool(json, "done", done);
    qdict_put_int(json, "ms", now_ms() - w->start_ms);
    client_tool_result(w->client_id, text, QOBJECT(json), false);
    wait_free(w);
}

static void G_GNUC_PRINTF(2, 3) wait_error(Wait *w, const char *fmt, ...)
{
    g_autofree char *text = NULL;
    va_list ap;

    va_start(ap, fmt);
    text = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    client_tool_result(w->client_id, text, NULL, true);
    wait_free(w);
}

static void wait_progress(Wait *w, int64_t now)
{
    QDict *params = qdict_new();
    g_autoptr(QDict) msg = request("notifications/progress", params);
    int64_t s = (now - w->start_ms) / 1000;
    g_autofree char *text = g_strdup_printf("vm-wait running for %" PRId64
                                            " s", s);

    qdict_put_obj(params, "progressToken", qobject_ref(w->progress_token));
    qdict_put_int(params, "progress", s);
    qdict_put_str(params, "message", text);
    client_send(msg);
}

/* until up: true once the call is answered */
static bool wait_check_up(Wait *w)
{
    g_autoptr(GPtrArray) list = registry_scan();
    g_autofree char *text = NULL;
    Vm *found = NULL;
    bool child = false;
    guint i, n = 0;

    if (w->pid >= 0) {
        g_autoptr(GPtrArray) of = vms_of_pid(list, w->pid, &child);

        n = of->len;
        found = n ? g_ptr_array_index(of, 0) : NULL;
    }
    for (i = 0; w->pid < 0 && i < list->len; i++) {
        Vm *vm = g_ptr_array_index(list, i);

        if (w->restarted && vm->pid == w->old_pid) {
            continue;           /* the process we wait to be replaced */
        }
        if (!strcmp(vm->name, w->name)) {
            found = vm;
            n++;
        }
    }
    if (n > 1 && child) {
        wait_error(w, "process %" PRId64 " started several VMs; use the PID"
                   " of one", w->pid);
        return true;
    }
    if (n > 1) {
        wait_error(w, "several VMs are named '%s'%s", w->name,
                   w->restarted ? "" : "; use the PID");
        return true;
    }
    if (!found) {
        if (w->pid >= 0 && !pid_alive(w->pid)) {
            text = g_strdup_printf("process %" PRId64 " ended before its VM"
                                   " came up, or never ran; look at the"
                                   " output of the command that started it",
                                   w->pid);
            wait_done(w, false, text, NULL);
            return true;
        }
        return false;
    }
    w->listed = true;
    if (!found->ready) {
        /* ready once it answers initialize; then the agent uses it */
        if (vm_connect(found, NULL)) {
            found->used = true;
        }
        return false;
    }
    if (w->old_pid >= 0) {
        text = g_strdup_printf("VM %s is up again after %.1f s, as pid %d"
                               " (it was pid %" PRId64 "): %s in %s",
                               found->name, wait_secs(w), found->pid,
                               w->old_pid, found->machine, found->cwd);
    } else if (child) {
        text = g_strdup_printf("VM %s (pid %d, started by process %" PRId64
                               ": use pid %d) is up after %.1f s: %s in %s",
                               found->name, found->pid, w->pid, found->pid,
                               wait_secs(w), found->machine, found->cwd);
    } else {
        text = g_strdup_printf("VM %s (pid %d) is up after %.1f s: %s in %s",
                               found->name, found->pid, wait_secs(w),
                               found->machine, found->cwd);
    }
    wait_done(w, true, text, vm_describe(found, true));
    return true;
}

/* until gone: true once the call is answered */
static bool wait_check_gone(Wait *w)
{
    g_autofree char *text = NULL;

    if (pid_alive(w->pid) &&
        !(w->file && !g_file_test(w->file, G_FILE_TEST_EXISTS))) {
        return false;
    }
    /* QEMU removes its registry file last, after it closed the disks */
    text = g_strdup_printf("%s has ended after %.1f s", w->label,
                           wait_secs(w));
    wait_done(w, true, text, NULL);
    return true;
}

static char *port_connect_error(Wait *w, int err)
{
    if (err == ECONNREFUSED) {
        return g_strdup_printf("the connection was refused: nothing listens"
                               " on %s (is the VM running, with hostfwd for"
                               " this port?)", w->target);
    }
    return g_strdup_printf("cannot connect to %s: %s", w->target,
                           strerror(err));
}

/* End the try now, saying what it saw (@why is taken) */
static void port_try_end(Wait *w, char *why)
{
    w->last_heard = w->answer->len > 0;
    if (w->last_heard) {
        g_free(w->heard);
        w->heard = show_bytes(w->answer->str, w->answer->len, PORT_SHOW_MAX);
    }
    port_close(w);
    g_free(w->last);
    w->last = why;
    w->next_try_ms = now_ms() + PORT_RETRY_MS;
}

static char *port_no_answer(Wait *w)
{
    g_autofree char *shown = NULL;

    if (!w->got) {
        return g_strdup_printf("it took the connection but sent nothing in"
                               " %.1f s: the guest may not answer yet, or"
                               " the server waits for the client to talk"
                               " first (give send)",
                               (now_ms() - w->try_start_ms) / 1000.0);
    }
    if (!w->answer->len) {
        return g_strdup_printf("it is a telnet server; vm-wait answered its"
                               " options, but no text came after them in"
                               " %.1f s: the guest may not be ready yet",
                               (now_ms() - w->try_start_ms) / 1000.0);
    }
    shown = show_bytes(w->answer->str, w->answer->len, PORT_SHOW_MAX);
    return g_strdup_printf("it answered \"%s\"%s, which does not match"
                           " expect, then sent nothing more for %.1f s",
                           shown,
                           w->telnet ? " after its telnet options" : "",
                           (now_ms() - w->last_rx_ms) / 1000.0);
}

static void port_succeed(Wait *w)
{
    g_autofree char *shown = show_bytes(w->answer->str, w->answer->len,
                                        PORT_SHOW_MAX);
    g_autofree char *text = NULL;
    QDict *json = qdict_new();

    if (!w->telnet) {
        text = g_strdup_printf("%s answered after %.1f s (try %d): \"%s\"",
                               w->target, wait_secs(w), w->tries, shown);
    } else if (w->answer->len) {
        text = g_strdup_printf("%s answered after %.1f s (try %d): \"%s\""
                               " (a telnet server: vm-wait answered its"
                               " options and took them out)", w->target,
                               wait_secs(w), w->tries, shown);
    } else {
        text = g_strdup_printf("%s answered after %.1f s (try %d) with"
                               " telnet options: a telnet server listens",
                               w->target, wait_secs(w), w->tries);
    }
    qdict_put_str(json, "answer", shown);
    qdict_put_int(json, "tries", w->tries);
    if (w->telnet) {
        qdict_put_bool(json, "telnet", true);
    }
    wait_done(w, true, text, json);
}

/*
 * Telnet: IAC with WILL, WONT, DO or DONT.  Most servers begin with it;
 * SVR4 in.telnetd (UnixWare, ICL DRS/NX) sends its "Unix(r) System V"
 * greeting first.  No text protocol sends these bytes.
 */
static bool port_is_telnet(const char *buf, size_t len)
{
    for (size_t i = 0; i + 1 < len; i++) {
        uint8_t c = buf[i + 1];

        if ((uint8_t)buf[i] == MCP_TELNET_IAC && c >= 251 && c <= 254) {
            return true;
        }
    }
    return len && (uint8_t)buf[0] == MCP_TELNET_IAC;
}

/*
 * A telnet server waits for answers to its options before it shows its
 * banner: answer them, and keep only the text.  False if the answer
 * could not be sent.
 */
static bool port_telnet(Wait *w, int fd, const char *buf, size_t len)
{
    g_autofree uint8_t *text = g_malloc(len);
    g_autoptr(GByteArray) reply = g_byte_array_new();
    size_t n = mcp_telnet_rx(&w->telnet_rx, (const uint8_t *)buf, len, text,
                             reply);

    g_string_append_len(w->answer, (const char *)text, n);
    return !reply->len ||
           sock_write_all(fd, (const char *)reply->data, reply->len);
}

static gboolean port_io(int fd, GIOCondition cond, gpointer opaque)
{
    Wait *w = opaque;
    char buf[1024];
    ssize_t n;

    if (!w->connected) {
        int err = 0;
#ifdef _WIN32
        /* SO_ERROR would be a WSA code, if it is kept at all */
        if (cond & G_IO_ERR) {
            err = sock_connect_errno ? sock_connect_errno : EIO;
        }
#else
        socklen_t len = sizeof(err);

        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) {
            err = errno;
        }
#endif
        w->fd_watch = 0;
        if (err) {
            port_try_end(w, port_connect_error(w, err));
            return G_SOURCE_REMOVE;
        }
        w->connected = true;
        if (w->send && w->send->len &&
            !sock_write_all(fd, w->send->str, w->send->len)) {
            port_try_end(w, g_strdup_printf("the connection closed while"
                                            " sending: %s",
                                            strerror(errno)));
            return G_SOURCE_REMOVE;
        }
        w->fd_watch = sock_watch(fd, G_IO_IN | G_IO_HUP | G_IO_ERR,
                                 port_io, w);
        return G_SOURCE_REMOVE;
    }

    n = sock_read(fd, buf, MIN(sizeof(buf), PORT_ANSWER_MAX - w->got));
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
        return G_SOURCE_CONTINUE;
    }
    if (n > 0) {
        w->last_rx_ms = now_ms();
        if (!w->telnet && port_is_telnet(buf, n)) {
            w->telnet = true;   /* the text before it stays in answer */
        }
        w->got += n;
        if (!w->telnet) {
            g_string_append_len(w->answer, buf, n);
        } else if (!port_telnet(w, fd, buf, n)) {
            w->fd_watch = 0;
            port_try_end(w, g_strdup_printf("the connection closed while"
                                            " answering its telnet options:"
                                            " %s", strerror(errno)));
            return G_SOURCE_REMOVE;
        }
        if (!w->expect ||
            (w->answer->len &&
             g_regex_match_full(w->expect, w->answer->str, w->answer->len, 0,
                                0, NULL, NULL))) {
            w->fd_watch = 0;
            port_succeed(w);
            return G_SOURCE_REMOVE;
        }
        if (w->got < PORT_ANSWER_MAX) {
            return G_SOURCE_CONTINUE;
        }
    }
    w->fd_watch = 0;
    if (!w->got) {
        port_try_end(w, g_strdup_printf("it took the connection and closed it"
                                        " after %" PRId64 " ms without a"
                                        " word: with QEMU user networking"
                                        " (hostfwd) that means nothing"
                                        " listens on that guest port yet, or"
                                        " the server dropped the client%s",
                                        now_ms() - w->try_start_ms,
                                        w->reserved ? ""
                                        : " (rshd drops clients whose source"
                                          " port is not below 1024, and this"
                                          " host did not allow one)"));
    } else {
        port_try_end(w, port_no_answer(w));
    }
    return G_SOURCE_REMOVE;
}

/*
 * Connect from a source port below 1024 when this host allows it, as
 * rshd and rlogind want; other servers don't mind.  macOS lets any user
 * bind those ports.  True if it got one.
 */
static bool port_bind_reserved(int fd, const struct addrinfo *ai)
{
    int i;

    for (i = 0; i < 16; i++) {
        struct sockaddr_storage ss = { .ss_family = ai->ai_family };
        uint16_t port = htons(512 + g_random_int_range(0, 512));
        socklen_t len;

        if (ai->ai_family == AF_INET) {
            ((struct sockaddr_in *)&ss)->sin_port = port;
            len = sizeof(struct sockaddr_in);
        } else if (ai->ai_family == AF_INET6) {
            ((struct sockaddr_in6 *)&ss)->sin6_port = port;
            len = sizeof(struct sockaddr_in6);
        } else {
            return false;
        }
        if (bind(fd, (struct sockaddr *)&ss, len) == 0) {
            return true;
        }
        if (errno != EADDRINUSE) {
            return false;       /* not allowed: any port will do */
        }
    }
    return false;
}

static void port_try_start(Wait *w)
{
    struct addrinfo *ai = w->addrs;
    int fd;

    w->tries++;
    w->try_start_ms = now_ms();
    w->last_rx_ms = 0;
    g_string_truncate(w->answer, 0);
    w->got = 0;
    w->telnet = false;
    mcp_telnet_rx_reset(&w->telnet_rx);
    fd = qemu_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) {
        port_try_end(w, g_strdup_printf("cannot make a socket: %s",
                                        strerror(errno)));
        return;
    }
    qemu_set_blocking(fd, false, NULL);
    w->fd = fd;
    w->reserved = port_bind_reserved(fd, ai);
#ifdef _WIN32
    /* before connect: an FD_CONNECT that came before it would be lost */
    w->fd_watch = sock_watch(fd, G_IO_OUT | G_IO_HUP | G_IO_ERR, port_io, w);
#endif
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) < 0 &&
        errno != EINPROGRESS && errno != EINTR) {
        port_try_end(w, port_connect_error(w, errno));
        return;
    }
#ifndef _WIN32
    /* writable once connected, or failed */
    w->fd_watch = g_unix_fd_add(fd, G_IO_OUT | G_IO_HUP | G_IO_ERR,
                                port_io, w);
#endif
}

static void wait_timeout(Wait *w)
{
    g_autofree char *text = NULL;
    QDict *json = qdict_new();

    switch (w->until) {
    case WAIT_UP:
        if (w->listed) {
            text = g_strdup_printf("%s is listed but does not answer after"
                                   " %.1f s: " ONE_CLIENT ", or it hangs",
                                   w->label, wait_secs(w));
        } else if (w->pid >= 0) {
            text = g_strdup_printf("process %" PRId64 " runs, but no lemu VM"
                                   " with that PID, or started by it, came"
                                   " up in %.1f s; was QEMU started with"
                                   " -mcp off?", w->pid, wait_secs(w));
        } else if (w->old_pid >= 0) {
            text = g_strdup_printf("no new process of VM '%s' came up in"
                                   " %.1f s; the old one (pid %" PRId64 ")"
                                   " %s", w->name, wait_secs(w), w->old_pid,
                                   pid_alive(w->old_pid) ? "still runs"
                                                         : "has ended");
        } else {
            text = g_strdup_printf("no VM named '%s' came up in %.1f s; look"
                                   " at the output of the command that"
                                   " started it", w->name, wait_secs(w));
        }
        break;
    case WAIT_GONE:
        text = g_strdup_printf("%s still runs after %.1f s", w->label,
                               wait_secs(w));
        break;
    case WAIT_PORT:
        /* a try still going says more, unless it only just began */
        if (w->fd >= 0 && (w->got || !w->last)) {
            port_try_end(w, w->connected ? port_no_answer(w)
                            : g_strdup_printf("connecting to %s did not"
                                              " finish", w->target));
        }
        text = g_strdup_printf("%s did not answer in %.1f s (%d tr%s); the"
                               " last try: %s", w->target, wait_secs(w),
                               w->tries, w->tries == 1 ? "y" : "ies",
                               w->last);
        if (w->heard && !w->last_heard) {
            char *more = g_strdup_printf("%s; an earlier try got \"%s\","
                                         " which does not match expect",
                                         text, w->heard);

            g_free(text);
            text = more;
        }
        qdict_put_int(json, "tries", w->tries);
        qdict_put_str(json, "last", w->last);
        if (w->heard) {
            qdict_put_str(json, "heard", w->heard);
        }
        break;
    }
    wait_done(w, false, text, json);
}

/* Look once; true when the call is answered (and @w freed) */
static bool wait_check(Wait *w)
{
    int64_t now = now_ms();

    switch (w->until) {
    case WAIT_UP:
        if (wait_check_up(w)) {
            return true;
        }
        break;
    case WAIT_GONE:
        if (wait_check_gone(w)) {
            return true;
        }
        break;
    case WAIT_PORT:
        /*
         * A server that has begun to talk (a banner, telnet options) may
         * take a while for the rest, such as a login prompt on a busy
         * guest: keep its try while it talks.  A new try would start
         * from the beginning, and load the guest with one more login.
         */
        if (w->fd >= 0 &&
            (w->last_rx_ms ? now - w->last_rx_ms >= PORT_QUIET_MS
                           : now - w->try_start_ms >= PORT_SILENT_MS)) {
            port_try_end(w, w->connected ? port_no_answer(w)
                            : g_strdup_printf("connecting to %s took more"
                                              " than 5 s", w->target));
        }
        if (w->fd < 0 && now >= w->next_try_ms && now < w->deadline_ms) {
            port_try_start(w);
        }
        break;
    }
    if (now >= w->deadline_ms) {
        wait_timeout(w);
        return true;
    }
    return false;
}

static gboolean wait_tick(gpointer opaque)
{
    Wait *w = opaque;
    int64_t now = now_ms();
    guint id = w->timer;

    if (w->progress_token && now >= w->next_progress_ms) {
        wait_progress(w, now);
        w->next_progress_ms = now + WAIT_PROGRESS_MS;
    }
    w->timer = 0;               /* so that wait_free leaves it to us */
    if (wait_check(w)) {
        return G_SOURCE_REMOVE;
    }
    w->timer = id;
    return G_SOURCE_CONTINUE;
}

/* An integer argument, also when it came as a string */
static bool arg_int(QDict *args, const char *key, int64_t *val)
{
    QObject *o = args ? qdict_get(args, key) : NULL;
    QNum *n = qobject_to(QNum, o);
    QString *s = qobject_to(QString, o);
    double d;

    if (!o) {
        return true;
    }
    if (n && qnum_get_try_int(n, val)) {
        return true;
    }
    if (n) {
        d = qnum_get_double(n);
        if (d == (int64_t)d) {
            *val = d;
            return true;
        }
    }
    return s && !qemu_strtoi64(qstring_get_str(s), NULL, 10, val);
}

/* false when the call was answered already */
static bool wait_vm_init(Wait *w, QObject *arg)
{
    QString *qs = qobject_to(QString, arg);
    QNum *qn = qobject_to(QNum, arg);
    const char *name = qs ? qstring_get_str(qs) : NULL;
    int64_t pid = -1;

    if (qn && qnum_get_try_int(qn, &pid) && pid > 0) {
        /* a PID */
    } else if (name && *name && strspn(name, "0123456789") == strlen(name)) {
        pid = g_ascii_strtoll(name, NULL, 10);
    } else if (!name || !*name) {
        wait_error(w, "vm-wait until %s needs vm: the name from -name, or"
                   " the PID", w->until == WAIT_UP ? "up" : "gone");
        return false;
    }
    w->pid = pid;
    if (pid < 0) {
        w->name = g_strdup(name);
    }

    if (w->restarted) {
        g_autoptr(GPtrArray) list = NULL;
        guint i;

        if (pid >= 0) {
            wait_error(w, "restarted needs the VM's name: a new process has"
                       " another PID");
            return false;
        }
        list = registry_scan();
        for (i = 0; i < list->len; i++) {
            Vm *vm = g_ptr_array_index(list, i);

            if (!strcmp(vm->name, name)) {
                if (w->old_pid >= 0) {
                    wait_error(w, "several VMs are named '%s'", name);
                    return false;
                }
                w->old_pid = vm->pid;
            }
        }
    }

    if (w->until == WAIT_GONE) {
        g_autoptr(GPtrArray) list = registry_scan();
        g_autofree char *path = NULL;
        Vm *found = NULL;
        bool child = false;
        guint i, n = 0;

        if (pid >= 0) {
            g_autoptr(GPtrArray) of = vms_of_pid(list, pid, &child);

            n = of->len;
            found = n ? g_ptr_array_index(of, 0) : NULL;
        }
        for (i = 0; pid < 0 && i < list->len; i++) {
            Vm *vm = g_ptr_array_index(list, i);

            if (!strcmp(vm->name, name)) {
                found = vm;
                n++;
            }
        }
        if (n > 1) {
            if (child) {
                wait_error(w, "process %" PRId64 " started several VMs; use"
                           " the PID of one", pid);
            } else {
                wait_error(w, "several VMs are named '%s'; use the PID",
                           name);
            }
            return false;
        }
        if (!found && pid < 0) {
            g_autofree char *text = g_strdup_printf("no VM named '%s' is"
                                                    " running", name);

            wait_done(w, true, text, NULL);
            return false;
        }
        if (found) {
            w->pid = found->pid;
            w->label = g_strdup_printf("VM %s (pid %d)", found->name,
                                       found->pid);
            path = g_strdup_printf("%s" G_DIR_SEPARATOR_S "%d.json",
                                   registry_dir, found->pid);
            if (g_file_test(path, G_FILE_TEST_EXISTS)) {
                w->file = g_steal_pointer(&path);
            }
        }
    }
    if (!w->label) {
        w->label = pid >= 0 ? g_strdup_printf("pid %" PRId64, pid)
                            : g_strdup_printf("VM '%s'", name);
    }
    return true;
}

/* false when the call was answered already */
static bool wait_port_init(Wait *w, QDict *args, int64_t port)
{
    const char *host = args ? qdict_get_try_str(args, "host") : NULL;
    const char *send = args ? qdict_get_try_str(args, "send") : NULL;
    const char *expect = args ? qdict_get_try_str(args, "expect") : NULL;
    struct addrinfo hints = { .ai_socktype = SOCK_STREAM };
    g_autofree char *service = NULL;
    g_autoptr(GError) gerr = NULL;
    int r;

    if (port < 1 || port > 65535) {
        wait_error(w, "vm-wait until port needs port, from 1 to 65535");
        return false;
    }
    host = host && *host ? host : "127.0.0.1";
    w->target = g_strdup_printf(strchr(host, ':') ? "[%s]:%" PRId64
                                                  : "%s:%" PRId64,
                                host, port);
    service = g_strdup_printf("%" PRId64, port);
    r = getaddrinfo(host, service, &hints, &w->addrs);
    if (r) {
        wait_error(w, "cannot find host '%s': %s", host, gai_strerror(r));
        return false;
    }
    if (expect) {
        w->expect = g_regex_new(expect, G_REGEX_RAW | G_REGEX_MULTILINE, 0,
                                &gerr);
        if (!w->expect) {
            wait_error(w, "bad expect: %s", gerr->message);
            return false;
        }
    }
    if (send) {
        w->send = mcp_unescape(send);
    }
    w->answer = g_string_new(NULL);
    return true;
}

static void client_vm_wait(QObject *id, QDict *params)
{
    QDict *args = qdict_get_qdict(params, "arguments");
    QDict *meta = qdict_get_qdict(params, "_meta");
    QObject *token = meta ? qdict_get(meta, "progressToken") : NULL;
    const char *until = args ? qdict_get_try_str(args, "until") : NULL;
    int64_t timeout = WAIT_DEFAULT_MS, port = -1;
    Wait *w = g_new0(Wait, 1);

    w->client_id = qobject_ref(id);
    w->progress_token = token ? qobject_ref(token) : NULL;
    w->pid = -1;
    w->old_pid = -1;
    w->fd = -1;
    w->start_ms = now_ms();
    w->next_progress_ms = w->start_ms + WAIT_PROGRESS_MS;
    waits = g_list_prepend(waits, w);

    if (!arg_int(args, "timeout-ms", &timeout) ||
        !arg_int(args, "port", &port)) {
        wait_error(w, "timeout-ms and port must be integers");
        return;
    }
    w->deadline_ms = w->start_ms + MIN(MAX(timeout, 0), MCP_WAIT_MAX_MS);
    if (!until || !strcmp(until, "up")) {
        w->until = WAIT_UP;
    } else if (!strcmp(until, "gone")) {
        w->until = WAIT_GONE;
    } else if (!strcmp(until, "port")) {
        w->until = WAIT_PORT;
    } else {
        wait_error(w, "until must be up, gone or port");
        return;
    }
    w->restarted = args && qdict_get_try_bool(args, "restarted", false);
    if (w->restarted && w->until != WAIT_UP) {
        wait_error(w, "restarted goes with until up");
        return;
    }

    if (w->until == WAIT_PORT ? !wait_port_init(w, args, port)
                              : !wait_vm_init(w, args ? qdict_get(args, "vm")
                                                      : NULL)) {
        return;
    }
    if (!wait_check(w)) {
        w->timer = g_timeout_add(WAIT_TICK_MS, wait_tick, w);
    }
}

static void client_tools_call(QObject *id, QDict *msg)
{
    QDict *params = qdict_get_qdict(msg, "params");
    const char *name = params ? qdict_get_try_str(params, "name") : NULL;
    QDict *args = params ? qdict_get_qdict(params, "arguments") : NULL;
    QObject *arg = args ? qdict_get(args, "vm") : NULL;
    Error *err = NULL;
    Vm *vm;

    if (!name) {
        client_reply_error(id, MCP_INVALID_PARAMS, "missing tool name",
                           NULL);
        return;
    }
    if (!strcmp(name, "vm-list")) {
        client_vm_list(id);
        return;
    }
    if (!strcmp(name, "vm-wait")) {
        client_vm_wait(id, params);
        return;
    }

    vm = vm_choose(id, arg);
    if (!vm) {
        return;
    }
    if (!vm_connect(vm, &err)) {
        /* its process runs, or the registry scan would have dropped it */
        g_autofree char *text = g_strdup_printf(
            "cannot reach VM %s (pid %d): %s; " ONE_CLIENT, vm->name,
            vm->pid, error_get_pretty(err));

        error_free(err);
        client_tool_result(id, text, NULL, true);
        return;
    }
    if (arg) {
        qdict_del(args, "vm");
    }
    vm_request(vm, CALL_CLIENT, id, msg);
}

static void client_cancelled(QDict *params)
{
    QObject *id = params ? qdict_get(params, "requestId") : NULL;
    GHashTableIter vi, ci;
    GList *l;
    Vm *vm;
    Call *call;

    if (!id) {
        return;
    }
    for (l = waits; l; l = l->next) {
        Wait *w = l->data;

        if (qobject_is_equal(w->client_id, id)) {
            wait_free(w);       /* a cancelled call gets no answer */
            return;
        }
    }
    g_hash_table_iter_init(&vi, vms);
    while (g_hash_table_iter_next(&vi, NULL, (gpointer *)&vm)) {
        g_hash_table_iter_init(&ci, vm->calls);
        while (g_hash_table_iter_next(&ci, NULL, (gpointer *)&call)) {
            QDict *p;
            g_autoptr(QDict) note = NULL;
            g_autofree char *line = NULL;

            if (call->kind != CALL_CLIENT ||
                !qobject_is_equal(call->client_id, id)) {
                continue;
            }
            if (!call->line) {
                /* already sent: tell the VM */
                p = qdict_new();
                qdict_put_int(p, "requestId", call->vm_id);
                note = request("notifications/cancelled", p);
                line = message_line(note);
            }
            g_hash_table_iter_remove(&ci);
            if (line) {
                vm_write(vm, line);
            }
            return;
        }
    }
}

static void client_initialize(QObject *id, QDict *params)
{
    const char *asked = params ? qdict_get_try_str(params, "protocolVersion")
                               : NULL;
    QDict *result = qdict_new();
    QDict *caps = qdict_new();
    QDict *tools = qdict_new();
    QDict *info = qdict_new();
    g_autofree char *text = g_strconcat(mcp_instructions,
                                        bridge_instructions, NULL);

    qdict_put_str(result, "protocolVersion",
                  mcp_protocol_supported(asked) ? asked
                                                : MCP_PROTOCOL_LATEST);
    qdict_put_bool(tools, "listChanged", false);
    qdict_put(caps, "tools", tools);
    qdict_put(result, "capabilities", caps);
    qdict_put_str(info, "name", "lemu");
    qdict_put_str(info, "version", QEMU_VERSION "-mcp");
    qdict_put(result, "serverInfo", info);
    qdict_put_str(result, "instructions", text);
    client_initialized = true;
    client_reply(id, QOBJECT(result));
}

static void client_message_in(const char *line)
{
    Error *err = NULL;
    QObject *obj = qobject_from_json(line, &err);
    g_autoptr(QDict) msg = qobject_to(QDict, obj);
    QDict *params;
    QObject *id;
    const char *method, *version;

    if (err) {
        client_reply_error(NULL, MCP_PARSE_ERROR, error_get_pretty(err),
                           NULL);
        error_free(err);
        return;
    }
    if (!msg) {
        client_reply_error(NULL, MCP_INVALID_REQUEST,
                           obj && qobject_type(obj) == QTYPE_QLIST
                           ? "batches are not supported"
                           : "a message must be a JSON object", NULL);
        qobject_unref(obj);
        return;
    }

    method = qdict_get_try_str(msg, "method");
    id = qdict_get(msg, "id");
    params = qdict_get_qdict(msg, "params");
    if (!method) {
        return;                 /* a response; we never send requests */
    }
    if (!id) {
        if (!strcmp(method, "notifications/cancelled")) {
            client_cancelled(params);
        }
        return;
    }

    version = mcp_meta_protocol(params);
    if (!client_initialized && version && !mcp_protocol_supported(version)) {
        QDict *data = qdict_new();

        qdict_put(data, "supported", mcp_protocol_list());
        qdict_put_str(data, "requested", version);
        client_reply_error(id, MCP_UNSUPPORTED_VERSION,
                           "Unsupported protocol version", QOBJECT(data));
        return;
    }

    if (!strcmp(method, "initialize")) {
        client_initialize(id, params);
    } else if (!strcmp(method, "ping")) {
        client_reply(id, QOBJECT(qdict_new()));
    } else if (!strcmp(method, "tools/list")) {
        client_tools_list(id);
    } else if (!strcmp(method, "tools/call")) {
        client_tools_call(id, msg);
    } else {
        g_autofree char *text = g_strdup_printf("unknown method '%s'",
                                                method);

        client_reply_error(id, MCP_METHOD_NOT_FOUND, text, NULL);
    }
}

/* @n bytes from stdin; false at its end */
static bool client_input(const char *buf, ssize_t n)
{
    char *nl;

    if (n <= 0) {
        /* the client closed stdin: it is done with us */
        g_main_loop_quit(loop);
        return false;
    }
    g_string_append_len(client_in, buf, n);
    while ((nl = memchr(client_in->str, '\n', client_in->len))) {
        g_autofree char *line = g_strndup(client_in->str,
                                          nl - client_in->str);

        g_string_erase(client_in, 0, nl - client_in->str + 1);
        if (*line && strspn(line, " \t\r") != strlen(line)) {
            client_message_in(line);
        }
    }
    if (client_in->len > LINE_MAX_BYTES) {
        g_string_truncate(client_in, 0);
        client_reply_error(NULL, MCP_PARSE_ERROR, "message too long", NULL);
    }
    return true;
}

#ifdef _WIN32

/*
 * Windows cannot wait for a pipe in GLib's main loop, so a thread
 * reads stdin and passes each piece on to it, in order
 */
static gboolean client_piece(gpointer opaque)
{
    GBytes *piece = opaque;
    gsize n;
    const char *buf = g_bytes_get_data(piece, &n);

    client_input(buf, n);
    g_bytes_unref(piece);
    return G_SOURCE_REMOVE;
}

static gpointer client_reader(gpointer opaque)
{
    char buf[65536];
    int n;

    do {
        n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        g_idle_add_full(G_PRIORITY_DEFAULT, client_piece,
                        g_bytes_new(buf, MAX(n, 0)), NULL);
    } while (n > 0);
    return NULL;
}

#else

static gboolean client_readable(int fd, GIOCondition cond, gpointer opaque)
{
    char buf[65536];
    ssize_t n;

    n = read(fd, buf, sizeof(buf));
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
        return G_SOURCE_CONTINUE;
    }
    return client_input(buf, n) ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

#endif

int lemu_mcp_main(int argc, char **argv, const char *cmd)
{
    if (argc > 1) {
        printf("Usage: %s\n"
               "An MCP server on stdin and stdout for all running lemu"
               " VMs.\n"
               "Add it to Claude Code with:\n"
               "  claude mcp add --scope user --transport stdio lemu -- %s\n",
               cmd, cmd);
        return strcmp(argv[1], "-h") && strcmp(argv[1], "--help");
    }

    error_init(argv[0]);
#ifdef _WIN32
    /* JSON lines go through as they are, without \r */
    _setmode(STDIN_FILENO, _O_BINARY);
    _setmode(STDOUT_FILENO, _O_BINARY);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    if (socket_init() < 0) {
        return 1;
    }

    registry_dir = mcp_registry_dir();
    my_session = g_getenv("CLAUDE_CODE_SESSION_ID");
    vms = g_hash_table_new_full(NULL, NULL, NULL, vm_free);
    client_in = g_string_new(NULL);
    loop = g_main_loop_new(NULL, false);

#ifdef _WIN32
    g_thread_unref(g_thread_new("lemu-mcp-stdin", client_reader, NULL));
#else
    g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR,
                  client_readable, NULL);
#endif
    g_main_loop_run(loop);
    return 0;
}
