/*
 * OpenGL for guest programs, run by the host's OpenGL
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_HOSTGL_H
#define HW_DISPLAY_HOSTGL_H

/* The memory of the calling program, used in the thread that makes the call */
typedef struct HostGLMem {
    void *opaque;
    /* how many bytes from the start could be copied: all, or up to a page */
    size_t (*read)(void *opaque, uint64_t addr, void *buf, size_t len);
    size_t (*write)(void *opaque, uint64_t addr, const void *buf, size_t len);
} HostGLMem;

typedef enum HostGLAnswer {
    HOSTGL_OK,
    HOSTGL_ERROR,               /* v0 is the errno */
    HOSTGL_NEED_PAGE,           /* fault, and make the same call again */
    HOSTGL_NOT_YET,             /* make the same call again, later */
} HostGLAnswer;

/*
 * One call of a guest program.  It is kept while it answers NEED_PAGE, so
 * that nothing is done twice when the program makes the call again.
 */
typedef struct HostGLCall {
    uint64_t args[8];

    uint64_t v0, v1;
    uint64_t fault;             /* the address of the page */
    bool fault_write;

    /* private to hostgl */
    HostGLAnswer answer;
    int stage;
    GArray *reads;
    unsigned next_read;
    uint8_t *batch;
    size_t batch_len, batch_at;
    uint64_t last;
    GArray *writes;
    unsigned next_write;
} HostGLCall;

/* False if this host has no OpenGL that hostgl can use */
bool hostgl_init(void);

void hostgl_call_init(HostGLCall *call, const uint64_t args[8]);
void hostgl_call_free(HostGLCall *call);
HostGLAnswer hostgl_call(HostGLCall *call, const HostGLMem *mem);

/* Forget every program: the guest has been reset */
void hostgl_reset(void);

/*
 * Show a finished frame at x, y on the guest's screen: rows of B, G, R, A
 * bytes, the top one first.  False if the screen can't take it there.  It is
 * called in hostgl's own thread, without the BQL.
 */
typedef bool HostGLPresent(void *opaque, int x, int y, const uint8_t *bgra,
                           size_t stride, int width, int height);
void hostgl_set_display(HostGLPresent *present, void *opaque);

#endif
