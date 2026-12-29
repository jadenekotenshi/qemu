/*
 * LEMU BBS: telnet and ssh to other computers, and the connections
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/sockets.h"
#include "qapi/error.h"
#include "bbs.h"

#ifndef _WIN32
#include <poll.h>
#endif
#ifdef CONFIG_LIBSSH
#include <libssh/libssh.h>
#endif

#define ESCAPE_CHAR 0x1d        /* Ctrl-] */

/* Wait up to @ms for a socket to read or write: > 0 ready, 0 timeout */
static int bbs_sock_wait(int fd, bool wr, int ms)
{
#ifndef _WIN32
    struct pollfd p = { .fd = fd, .events = wr ? POLLOUT : POLLIN };

    return poll(&p, 1, ms);
#else
    SOCKET s = _get_osfhandle(fd);
    fd_set set, err;
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };

    FD_ZERO(&set);
    FD_ZERO(&err);
    FD_SET(s, &set);
    FD_SET(s, &err);
    return select(0, wr ? NULL : &set, wr ? &set : NULL, &err, &tv);
#endif
}

/* Send all of @buf on a non-blocking socket */
static bool bbs_sock_send(int fd, const uint8_t *buf, int len)
{
    while (len > 0) {
        ssize_t n = send(fd, buf, len, 0);

        if (n > 0) {
            buf += n;
            len -= n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                             errno == EINTR)) {
            bbs_sock_wait(fd, true, 1000);
        } else {
            return false;
        }
    }
    return true;
}

/*
 * Connect to @host @port: returns the socket, or -1 with a message to
 * the guest. Ctrl-C from the guest gives up.
 */
static int bbs_connect(Bbs *b, const char *host, const char *port)
{
    struct addrinfo hints = { .ai_socktype = SOCK_STREAM };
    struct addrinfo *res, *ai;
    int fd = -1, r, err = ETIMEDOUT;

    r = getaddrinfo(host, port, &hints, &res);
    if (r) {
        bbs_printf(b, "%s: %s\n", host, gai_strerror(r));
        return -1;
    }
    for (ai = res; ai && fd < 0; ai = ai->ai_next) {
        int64_t end = bbs_now_ms() + 15000;

        fd = qemu_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        qemu_set_blocking(fd, false, NULL);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        err = errno;
        if (err == EINPROGRESS || err == EWOULDBLOCK || err == EAGAIN) {
            err = ETIMEDOUT;
            while (bbs_now_ms() < end) {
                int c;

                r = bbs_sock_wait(fd, true, 100);
                if (r > 0) {
                    int e = 0;
                    socklen_t l = sizeof(e);

                    getsockopt(fd, SOL_SOCKET, SO_ERROR, (void *)&e, &l);
                    if (!e) {
                        goto connected;
                    }
                    err = e;
                    break;
                }
                c = bbs_getc(b, 0);
                if (c == 0x03 || bbs_stop(c)) {
                    err = EINTR;
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
        if (err == EINTR) {
            break;
        }
    }
connected:
    freeaddrinfo(res);
    if (fd < 0 && !b->dead) {
        bbs_printf(b, "%s: %s\n", host, err == EINTR ? "interrupted" :
                   g_strerror(err));
    }
    return fd;
}

/* Telnet */

#define IAC     255
#define DONT    254
#define DO      253
#define WONT    252
#define WILL    251
#define SB      250
#define SE      240

#define T_BINARY    0
#define T_ECHO      1
#define T_SGA       3
#define T_TTYPE     24
#define T_NAWS      31

typedef struct Tn {
    Bbs *b;
    int fd;
    int state;                  /* 0 data, 1 IAC, 2 option, 3 SB, 4 SB IAC */
    int verb;
    uint8_t sb[64];
    int sblen;
    bool us[256];               /* options on at our end */
    bool him[256];              /* options on at the server */
    bool cr;
} Tn;

/* A telnet, ssh, SLIP or PPP connection; +++ keeps it open for ATO */
struct BbsLink {
    char *host;
    bool escape;                /* Ctrl-] leaves */
    bool dialed;                /* from ATD: talks like a modem */
    Tn tn;                      /* telnet, if tn.fd >= 0 */
    BbsIp *ip;                  /* or SLIP or PPP */
#ifdef CONFIG_LIBSSH
    ssh_session s;              /* or ssh */
    ssh_channel ch;
#endif
};

static void bbs_link_run(Bbs *b);

static void tn_send(Tn *t, const uint8_t *buf, int len)
{
    bbs_sock_send(t->fd, buf, len);
}

static void tn_cmd(Tn *t, int verb, int opt)
{
    uint8_t c[3] = { IAC, verb, opt };

    tn_send(t, c, 3);
}

static void tn_option(Tn *t, int verb, int opt)
{
    static const uint8_t naws[] = {
        IAC, SB, T_NAWS, 0, 80, 0, 24, IAC, SE
    };

    switch (verb) {
    case WILL:
        if (opt == T_ECHO || opt == T_SGA || opt == T_BINARY) {
            if (!t->him[opt]) {
                t->him[opt] = true;
                tn_cmd(t, DO, opt);
            }
        } else {
            tn_cmd(t, DONT, opt);
        }
        break;
    case WONT:
        if (t->him[opt]) {
            t->him[opt] = false;
            tn_cmd(t, DONT, opt);
        }
        break;
    case DO:
        if (opt == T_TTYPE || opt == T_NAWS || opt == T_SGA ||
            opt == T_BINARY) {
            if (!t->us[opt]) {
                t->us[opt] = true;
                tn_cmd(t, WILL, opt);
            }
            if (opt == T_NAWS) {
                tn_send(t, naws, sizeof(naws));
            }
        } else {
            tn_cmd(t, WONT, opt);
        }
        break;
    case DONT:
        if (t->us[opt]) {
            t->us[opt] = false;
            tn_cmd(t, WONT, opt);
        }
        break;
    }
}

static void tn_subneg(Tn *t)
{
    static const uint8_t ttype[] = {
        IAC, SB, T_TTYPE, 0, 'V', 'T', '1', '0', '0', IAC, SE
    };

    if (t->sblen >= 2 && t->sb[0] == T_TTYPE && t->sb[1] == 1) {
        tn_send(t, ttype, sizeof(ttype));
    }
}

/* Data from the server: answer its options, return what the guest sees */
static int tn_input(Tn *t, const uint8_t *in, int n, uint8_t *out)
{
    int o = 0;

    for (int i = 0; i < n; i++) {
        uint8_t c = in[i];

        switch (t->state) {
        case 0:
            if (c == IAC) {
                t->state = 1;
            } else if (t->cr && c == 0 && !t->him[T_BINARY]) {
                t->cr = false;
            } else {
                t->cr = c == '\r';
                out[o++] = c;
            }
            break;
        case 1:
            t->state = 0;
            if (c == IAC) {
                out[o++] = c;
            } else if (c >= WILL && c <= DONT) {
                t->verb = c;
                t->state = 2;
            } else if (c == SB) {
                t->sblen = 0;
                t->state = 3;
            }
            break;
        case 2:
            tn_option(t, t->verb, c);
            t->state = 0;
            break;
        case 3:
            if (c == IAC) {
                t->state = 4;
            } else if (t->sblen < sizeof(t->sb)) {
                t->sb[t->sblen++] = c;
            }
            break;
        case 4:
            if (c == SE) {
                tn_subneg(t);
                t->state = 0;
            } else {
                if (c == IAC && t->sblen < sizeof(t->sb)) {
                    t->sb[t->sblen++] = c;
                }
                t->state = 3;
            }
            break;
        }
    }
    return o;
}

/*
 * Move bytes both ways until the server or the guest ends it. Returns
 * 0 when the server closed, 1 when the guest left with Ctrl-],
 * BBS_ESCAPE for +++, or a hangup.
 */
static int tn_relay(Tn *t, bool escape)
{
    g_autofree uint8_t *buf = g_malloc(4096);
    g_autofree uint8_t *out = g_malloc(8192 + 8);

    for (;;) {
        int r = bbs_sock_wait(t->fd, false, 10);
        int n, o;

        if (r > 0) {
            ssize_t got = recv(t->fd, buf, 4096, 0);

            if (got == 0) {
                return 0;
            }
            if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                errno != EINTR) {
                return 0;
            }
            if (got > 0) {
                o = tn_input(t, buf, got, out);
                if (!bbs_write(t->b, out, o)) {
                    return t->b->dead;
                }
            }
        } else if (r < 0 && errno != EINTR) {
            return 0;
        }

        n = bbs_read(t->b, buf, 4096, 0);
        if (n == BBS_TIMEOUT) {
            continue;
        }
        if (n < 0) {
            return n;
        }
        o = 0;
        for (int i = 0; i < n; i++) {
            uint8_t c = buf[i];

            if (escape && c == ESCAPE_CHAR) {
                bbs_sock_send(t->fd, out, o);
                return 1;
            }
            if (c == IAC) {
                out[o++] = IAC;
                out[o++] = IAC;
            } else if (c == '\r' && !t->us[T_BINARY]) {
                out[o++] = c;
                if (i + 1 == n || buf[i + 1] != '\n') {
                    out[o++] = 0;
                }
            } else {
                out[o++] = c;
            }
        }
        if (!bbs_sock_send(t->fd, out, o)) {
            return 0;
        }
    }
}

/*
 * telnet: @escape lets Ctrl-] leave, @dialed came from ATD and talks
 * like a modem. Returns false if it could not connect.
 */
bool bbs_telnet(Bbs *b, const char *host, const char *port, bool escape,
                bool dialed)
{
    BbsLink *l;
    int fd;

    /* A new call hangs up the one kept after +++ */
    bbs_link_close(b);
    if (!dialed) {
        bbs_printf(b, "Trying %s...\n", host);
    }
    fd = bbs_connect(b, host, port);
    if (fd < 0) {
        if (dialed && !b->dead) {
            bbs_result(b, BBS_NO_CARRIER);
        }
        return false;
    }
    if (dialed) {
        bbs_result(b, BBS_CONNECT);
    } else {
        bbs_printf(b, "Connected to %s.\n", host);
        if (escape) {
            bbs_puts(b, "Escape character is '^]'.\n");
        }
    }
    l = g_new0(BbsLink, 1);
    l->host = g_strdup(host);
    l->escape = escape;
    l->dialed = dialed;
    l->tn.b = b;
    l->tn.fd = fd;
    b->link = l;
    bbs_link_run(b);
    return true;
}

/* ssh */

#ifdef CONFIG_LIBSSH

static bool ssh_ask(Bbs *b, const char *prompt, char *ans, int size,
                    bool echo)
{
    int n;

    bbs_puts(b, prompt);
    n = bbs_readline(b, ans, size, echo);
    if (!echo) {
        bbs_puts(b, "\n");
    }
    return n >= 0;
}

static int ssh_kbdint(Bbs *b, ssh_session s)
{
    int rc = ssh_userauth_kbdint(s, NULL, NULL);

    while (rc == SSH_AUTH_INFO) {
        const char *instr = ssh_userauth_kbdint_getinstruction(s);
        int n = ssh_userauth_kbdint_getnprompts(s);

        if (instr && instr[0]) {
            bbs_printf(b, "%s\n", instr);
        }
        for (int i = 0; i < n; i++) {
            char echo = 0;
            const char *p = ssh_userauth_kbdint_getprompt(s, i, &echo);
            char ans[BBS_LINE_MAX];

            if (!ssh_ask(b, p, ans, sizeof(ans), echo)) {
                return SSH_AUTH_ERROR;
            }
            ssh_userauth_kbdint_setanswer(s, i, ans);
            memset(ans, 0, sizeof(ans));
        }
        rc = ssh_userauth_kbdint(s, NULL, NULL);
    }
    return rc;
}

/* Show the host key and ask; with ssh-keys=on, known_hosts first */
static bool ssh_check_host(Bbs *b, ssh_session s, const char *host)
{
    ssh_key key = NULL;
    unsigned char *hash = NULL;
    size_t hlen;
    char *fp;
    char ans[16];
    bool ok;

    if (b->ssh_keys) {
        switch (ssh_session_is_known_server(s)) {
        case SSH_KNOWN_HOSTS_OK:
            return true;
        case SSH_KNOWN_HOSTS_CHANGED:
        case SSH_KNOWN_HOSTS_OTHER:
            bbs_printf(b, "WARNING: the host key of %s has changed!\n"
                       "Fix ~/.ssh/known_hosts on the host first.\n", host);
            return false;
        default:
            break;
        }
    }
    if (ssh_get_server_publickey(s, &key) != SSH_OK) {
        return false;
    }
    ok = ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash,
                                &hlen) == 0;
    ssh_key_free(key);
    if (!ok) {
        return false;
    }
    fp = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, hlen);
    ssh_clean_pubkey_hash(&hash);
    bbs_printf(b, "The host key of %s is\n%s\n", host, fp ? fp : "?");
    ssh_string_free_char(fp);
    if (!ssh_ask(b, "Connect (yes/no)? ", ans, sizeof(ans), true) ||
        (g_ascii_strcasecmp(ans, "yes") && g_ascii_strcasecmp(ans, "y"))) {
        return false;
    }
    if (b->ssh_keys) {
        ssh_session_update_known_hosts(s);
    }
    return true;
}

/* Like tn_relay: 0 closed, 1 Ctrl-], BBS_ESCAPE or a hangup */
static int ssh_relay(Bbs *b, ssh_channel ch, bool escape)
{
    g_autofree uint8_t *buf = g_malloc(4096);

    for (;;) {
        int n = ssh_channel_read_timeout(ch, buf, 4096, 0, 10);

        if (n == SSH_ERROR) {
            return 0;
        }
        if (n > 0 && !bbs_write(b, buf, n)) {
            return b->dead;
        }
        n = ssh_channel_read_nonblocking(ch, buf, 4096, 1);
        if (n > 0 && !bbs_write(b, buf, n)) {
            return b->dead;
        }
        if (ssh_channel_is_eof(ch) || ssh_channel_is_closed(ch)) {
            return 0;
        }
        n = bbs_read(b, buf, 4096, 0);
        if (n == BBS_TIMEOUT) {
            continue;
        }
        if (n < 0) {
            return n;
        }
        if (escape) {
            uint8_t *e = memchr(buf, ESCAPE_CHAR, n);

            if (e) {
                ssh_channel_write(ch, buf, e - buf);
                return 1;
            }
        }
        if (ssh_channel_write(ch, buf, n) == SSH_ERROR) {
            return 0;
        }
    }
}

/* ssh [-E] [-p PORT] [-l USER] [USER@]HOST [PORT] */
void bbs_ssh(Bbs *b, int argc, char **argv)
{
    g_autofree char *user = NULL;
    g_autofree char *host = NULL;
    const char *port = "22";
    bool escape = true;
    ssh_session s;
    BbsLink *l;
    ssh_channel ch = NULL;
    long timeout = 15;
    int iport, rc;
    char line[BBS_LINE_MAX];

    bbs_link_close(b);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-E")) {
            escape = false;
        } else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            port = argv[++i];
        } else if (!strcmp(argv[i], "-l") && i + 1 < argc) {
            g_free(user);
            user = g_strdup(argv[++i]);
        } else if (!host && argv[i][0] != '-') {
            char *at = strrchr(argv[i], '@');

            if (at) {
                g_free(user);
                user = g_strndup(argv[i], at - argv[i]);
                host = g_strdup(at + 1);
            } else {
                host = g_strdup(argv[i]);
            }
        } else if (host && g_ascii_isdigit(argv[i][0])) {
            port = argv[i];
        } else {
            host = NULL;
            break;
        }
    }
    iport = atoi(port);
    if (!host || !host[0] || iport <= 0 || iport > 65535) {
        bbs_puts(b, "Usage: ssh [-E] [-p PORT] [USER@]HOST [PORT]\n");
        return;
    }
    if (!user) {
        if (!ssh_ask(b, "login: ", line, sizeof(line), true) || !line[0]) {
            return;
        }
        user = g_strdup(line);
    }

    s = ssh_new();
    if (!s) {
        return;
    }
    ssh_options_set(s, SSH_OPTIONS_HOST, host);
    ssh_options_set(s, SSH_OPTIONS_PORT, &iport);
    ssh_options_set(s, SSH_OPTIONS_USER, user);
    ssh_options_set(s, SSH_OPTIONS_TIMEOUT, &timeout);
#if LIBSSH_VERSION_INT >= SSH_VERSION_INT(0, 9, 0)
    if (!b->ssh_keys) {
        /* The host user's ~/.ssh/config is not the guest's */
        bool no = false;

        ssh_options_set(s, SSH_OPTIONS_PROCESS_CONFIG, &no);
    }
#endif
    bbs_printf(b, "Connecting to %s...\n", host);
    if (ssh_connect(s) != SSH_OK) {
        bbs_printf(b, "ssh: %s\n", ssh_get_error(s));
        goto out;
    }
    if (!ssh_check_host(b, s, host)) {
        bbs_puts(b, "ssh: not connected\n");
        goto out;
    }

    rc = ssh_userauth_none(s, NULL);
    if (rc != SSH_AUTH_SUCCESS && b->ssh_keys) {
        rc = ssh_userauth_publickey_auto(s, NULL, NULL);
    }
    for (int tries = 0; rc != SSH_AUTH_SUCCESS && tries < 3; tries++) {
        int methods = ssh_userauth_list(s, NULL);

        if (methods & SSH_AUTH_METHOD_PASSWORD) {
            g_autofree char *p = g_strdup_printf("%s@%s's password: ",
                                                 user, host);

            if (!ssh_ask(b, p, line, sizeof(line), false)) {
                goto out;
            }
            rc = ssh_userauth_password(s, NULL, line);
            memset(line, 0, sizeof(line));
        } else if (methods & SSH_AUTH_METHOD_INTERACTIVE) {
            rc = ssh_kbdint(b, s);
        } else {
            break;
        }
        if (rc == SSH_AUTH_ERROR || b->dead || b->escaped) {
            break;
        }
        if (rc != SSH_AUTH_SUCCESS) {
            bbs_puts(b, "Permission denied, please try again.\n");
        }
    }
    if (rc != SSH_AUTH_SUCCESS) {
        if (!b->dead && !b->escaped) {
            bbs_puts(b, b->ssh_keys ? "ssh: permission denied\n" :
                     "ssh: permission denied (keys need ssh-keys=on)\n");
        }
        goto out;
    }

    ch = ssh_channel_new(s);
    if (!ch || ssh_channel_open_session(ch) != SSH_OK ||
        ssh_channel_request_pty_size(ch, "vt100", 80, 24) != SSH_OK ||
        ssh_channel_request_shell(ch) != SSH_OK) {
        bbs_printf(b, "ssh: %s\n", ssh_get_error(s));
        goto out;
    }
    if (escape) {
        bbs_puts(b, "Escape character is '^]'.\n");
    }
    l = g_new0(BbsLink, 1);
    l->host = g_strdup(host);
    l->escape = escape;
    l->tn.fd = -1;
    l->s = s;
    l->ch = ch;
    b->link = l;
    bbs_link_run(b);
    return;

out:
    if (ch) {
        ssh_channel_close(ch);
        ssh_channel_free(ch);
    }
    ssh_disconnect(s);
    ssh_free(s);
}

#else

void bbs_ssh(Bbs *b, int argc, char **argv)
{
    bbs_puts(b, "ssh: this LEMU was built without libssh\n");
}

#endif

/* slip and ppp; @dialed came from ATD and talks like a modem */
void bbs_ip(Bbs *b, bool ppp, bool dialed)
{
    BbsLink *l;
    BbsIp *ip;

    bbs_link_close(b);
    ip = bbs_ip_new(b, ppp, dialed);
    if (!ip) {
        return;
    }
    l = g_new0(BbsLink, 1);
    l->dialed = dialed;
    l->tn.fd = -1;
    l->ip = ip;
    b->link = l;
    bbs_link_run(b);
}

/* The connection */

static void bbs_link_free(BbsLink *l)
{
    if (l->ip) {
        bbs_ip_free(l->ip);
    }
#ifdef CONFIG_LIBSSH
    if (l->ch) {
        ssh_channel_close(l->ch);
        ssh_channel_free(l->ch);
        ssh_disconnect(l->s);
        ssh_free(l->s);
    }
#endif
    if (l->tn.fd >= 0) {
        close(l->tn.fd);
    }
    g_free(l->host);
    g_free(l);
}

/* Relay until it ends; after +++ keep it, for ATO */
static void bbs_link_run(Bbs *b)
{
    BbsLink *l = b->link;
    int r;

    if (l->ip) {
        r = bbs_ip_relay(l->ip);
    } else
#ifdef CONFIG_LIBSSH
    if (l->ch) {
        r = ssh_relay(b, l->ch, l->escape);
    } else
#endif
    {
        r = tn_relay(&l->tn, l->escape);
    }
    if (r == BBS_ESCAPE) {
        /* The prompt says OK: ATO goes back, ATH hangs up */
        return;
    }
    if (!bbs_gone(r)) {
        if (l->dialed) {
            bbs_puts(b, "\n");
            bbs_result(b, BBS_NO_CARRIER);
        } else if (l->ip) {
            bbs_puts(b, "\nPPP ended.\n");
        } else if (l->tn.fd < 0) {
            bbs_printf(b, "\nConnection to %s closed.\n", l->host);
        } else {
            bbs_puts(b, "\nConnection closed.\n");
        }
    }
    b->link = NULL;
    bbs_link_free(l);
}

/* ATO: back to the connection that +++ left */
void bbs_link_resume(Bbs *b)
{
    if (!b->link) {
        bbs_result(b, BBS_NO_CARRIER);
        return;
    }
    bbs_result(b, BBS_CONNECT);
    bbs_link_run(b);
}

/* ATH, ATZ, a new call or a hangup */
void bbs_link_close(Bbs *b)
{
    if (b->link) {
        bbs_link_free(b->link);
        b->link = NULL;
    }
}
