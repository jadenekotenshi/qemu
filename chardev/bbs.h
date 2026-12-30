/*
 * LEMU BBS: a command line for the guest on a serial port
 *
 * The session code reads and writes the line like a program on a
 * terminal, in a thread of its own. BbsOps moves its bytes: char-bbs.c
 * to and from the guest's serial port.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef CHARDEV_BBS_H
#define CHARDEV_BBS_H

#include "qapi/qapi-builtin-types.h"

#define BBS_TIMEOUT     (-1)    /* nothing came in time */
#define BBS_HANGUP      (-2)    /* the guest dropped DTR */
#define BBS_QUIT        (-3)    /* the chardev goes away */

#define BBS_INTR        (-4)    /* Ctrl-C at the prompt */
#define BBS_AUTO_ZMODEM (-5)    /* the guest started a ZMODEM upload */
#define BBS_AUTO_KERMIT (-6)    /* a Kermit packet came */
#define BBS_ESCAPE      (-7)    /* the guest sent +++, like to a modem */
#define BBS_AUTO_SLIP   (-8)    /* a SLIP packet came */
#define BBS_AUTO_PPP    (-9)    /* the guest starts PPP */

#define BBS_LINE_MAX    256

/* Flow control */
#define BBS_FLOW_RTSCTS  1      /* RTS from the guest, CTS to it */
#define BBS_FLOW_XONXOFF 2      /* XON and XOFF in the data, both ways */

/* The line is gone: the guest hung up, or the chardev goes away */
static inline bool bbs_gone(int r)
{
    return r == BBS_HANGUP || r == BBS_QUIT;
}

/* Stop what the session does: the line is gone, or the guest sent +++ */
static inline bool bbs_stop(int r)
{
    return bbs_gone(r) || r == BBS_ESCAPE;
}

typedef struct BbsOps {
    /*
     * Wait up to @ms milliseconds (-1: for ever) for bytes from the
     * guest. Returns how many it put in @buf, or BBS_TIMEOUT, BBS_HANGUP,
     * BBS_QUIT or BBS_ESCAPE.
     */
    int (*read)(void *opaque, uint8_t *buf, int len, int ms);
    /*
     * Queue bytes for the guest, waiting while the queue is full.
     * Returns 0, or BBS_HANGUP or BBS_QUIT.
     */
    int (*write)(void *opaque, const uint8_t *buf, int len);
    /* Forget the bytes the guest has not taken yet */
    void (*drop_output)(void *opaque);
    /* After a hangup: start a new session */
    void (*reset)(void *opaque);
    /* Make read return BBS_TIMEOUT now. From any thread. */
    void (*wake)(void *opaque);
    /* The flow control to use from now on: BBS_FLOW_* */
    void (*flow)(void *opaque, int flow);
    /*
     * The modem escape: @c three times, with @guard_ms of quiet before
     * and after, makes read return BBS_ESCAPE once. @c < 0: off.
     */
    void (*escape)(void *opaque, int c, int guard_ms);
} BbsOps;

typedef struct BbsLink BbsLink;
typedef struct BbsNet BbsNet;
typedef struct BbsIp BbsIp;

typedef struct Bbs {
    const BbsOps *ops;
    void *opaque;

    /* Options */
    const char *label;          /* the chardev's id */
    char *root;                 /* host folder, NULL: no file commands */
    char *root_real;            /* the same, symbolic links resolved */
    bool net;                   /* telnet, ssh, SLIP and PPP allowed */
    bool ssh_keys;              /* ssh may use the host user's keys */
    int flow_opt;               /* BBS_FLOW_*, after ATZ and a hangup */

    BbsNet *ipnet;              /* the network for SLIP and PPP */

    /* Input */
    uint8_t ibuf[4096];
    int ipos, ilen;
    uint8_t back[16];           /* bytes given back with bbs_unget */
    int nback;
    int dead;                   /* BBS_HANGUP or BBS_QUIT once it happened */
    bool escaped;               /* +++ came: reads give BBS_ESCAPE */

    /* Session */
    char *cwd;                  /* folder below root: "" or "a/b" */
    int flow;                   /* BBS_FLOW_*, AT&K and flow change it */
    bool greeted;
    bool prompt;
    bool last_cr;

    /* Hayes modem settings */
    bool echo;                  /* E1: echo at the prompt */
    bool verbose;               /* V1: words, V0: numbers */
    bool quiet;                 /* Q1: no result codes */
    uint8_t sreg[32];           /* S registers */
    BbsLink *link;              /* what +++ left, for ATO */
} Bbs;

/* Hayes result codes */
#define BBS_OK          0
#define BBS_CONNECT     1
#define BBS_NO_CARRIER  3
#define BBS_ERROR       4

/* Line I/O, for the session thread */
int bbs_getc(Bbs *b, int ms);
int bbs_read(Bbs *b, uint8_t *buf, int len, int ms);
void bbs_unget(Bbs *b, const uint8_t *buf, int len);
bool bbs_write(Bbs *b, const void *buf, int len);
void bbs_puts(Bbs *b, const char *s);
void G_GNUC_PRINTF(2, 3) bbs_printf(Bbs *b, const char *fmt, ...);
void bbs_purge(Bbs *b, int quiet_ms);
void bbs_drop_output(Bbs *b);
void bbs_raw(Bbs *b, bool raw);
void bbs_result(Bbs *b, int code);
int64_t bbs_now_ms(void);

/* The session: runs until the chardev goes away */
void bbs_main(Bbs *b);
int bbs_readline(Bbs *b, char *line, int size, bool echo);

/* Files in the host folder */
typedef struct BbsFile {
    char *path;                 /* host path */
    char *name;                 /* the name the guest sees */
    int64_t size;
    int64_t mtime;
} BbsFile;

GPtrArray *bbs_files(Bbs *b, int argc, char **argv, bool verbose);
void bbs_file_free(gpointer f);

typedef struct BbsUpload {
    FILE *f;
    char *path;                 /* final host path */
    char *tmp;                  /* written here, renamed at the end */
    char *name;
    int64_t len;
} BbsUpload;

BbsUpload *bbs_upload_open(Bbs *b, const char *name, char **err);
bool bbs_upload_write(BbsUpload *u, const void *buf, size_t len);
bool bbs_upload_close(BbsUpload *u, bool keep, int64_t size, int64_t mtime);
char *bbs_list(Bbs *b, bool crlf);
bool bbs_chdir(Bbs *b, const char *dir, char **err);

/* Transfers: they print their result once the line is free again */
void bbs_zmodem_send(Bbs *b, GPtrArray *files);
void bbs_zmodem_recv(Bbs *b);
void bbs_xmodem_send(Bbs *b, GPtrArray *files, bool ymodem, bool k1);
void bbs_xmodem_recv(Bbs *b, const char *name, bool ymodem);
void bbs_kermit_send(Bbs *b, GPtrArray *files);
void bbs_kermit_recv(Bbs *b);
void bbs_kermit_server(Bbs *b);

/* Network */
bool bbs_telnet(Bbs *b, const char *host, const char *port, bool escape,
                bool dialed);
void bbs_ssh(Bbs *b, int argc, char **argv);
void bbs_ip(Bbs *b, bool ppp, bool dialed);
void bbs_link_resume(Bbs *b);
void bbs_link_close(Bbs *b);

/* SLIP and PPP: the network, for the main thread */
BbsNet *bbs_net_new(Bbs *b, strList *hostfwd);
void bbs_net_quit(BbsNet *n);
void bbs_net_free(BbsNet *n);

/* and the guest's end, for the session thread */
BbsIp *bbs_ip_new(Bbs *b, bool ppp, bool dialed);
int bbs_ip_relay(BbsIp *ip);
void bbs_ip_free(BbsIp *ip);

/* Checks */
uint16_t bbs_crc16(uint16_t crc, const uint8_t *buf, size_t len);
uint32_t bbs_crc32(uint32_t crc, const uint8_t *buf, size_t len);

#endif
