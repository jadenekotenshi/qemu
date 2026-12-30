/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM: the console on the frame buffer, 80 x 34 characters,
 * with the escape sequences of a Sun terminal.  The kernel writes its console
 * with it as well.
 */
#include "prom.h"
#include "font.h"

#define WIDTH           1152
#define HEIGHT          900
#define COLS            80
#define ROWS            34
#define CW              12
#define CH              22
#define LEFT            ((WIDTH - COLS * CW) / 2)
#define TOP             ((HEIGHT - ROWS * CH) / 2)

int fb_address, fb_type, fb_there, screen_x, screen_y;

static struct {
    u8 inverse, screen_inverse, esc, nparam, nscroll;
    int param[4];
} t;

/* four pixels of the colour frame buffer, the leftmost in the low byte */
static const u32 nibble[16] = {
    0x00000000, 0xff000000, 0x00ff0000, 0xffff0000,
    0x0000ff00, 0xff00ff00, 0x00ffff00, 0xffffff00,
    0x000000ff, 0xff0000ff, 0x00ff00ff, 0xffff00ff,
    0x0000ffff, 0xff00ffff, 0x00ffffff, 0xffffffff,
};

static int color(void)
{
    return fb_type != 2;
}

static int stride(void)
{
    return color() ? WIDTH : WIDTH / 8;
}

static u8 *line(int y)
{
    return (u8 *)fb_address + (TOP + y * CH) * stride() +
           (color() ? LEFT : LEFT / 8);
}

/* one row of a character: bit 11 is the leftmost pixel */
static void put_bits(u8 *p, int x, u32 bits)
{
    if (color()) {
        u32 *q = (u32 *)(p + x * CW);

        q[0] = nibble[bits >> 8];
        q[1] = nibble[(bits >> 4) & 15];
        q[2] = nibble[bits & 15];
    } else {
        int bit = x * CW, shift = bit & 7;
        u32 r = 0, v;
        u16 *q;

        for (int i = 0; i < CW; i++) {          /* the leftmost is bit 0 */
            if (bits & (0x800 >> i)) {
                r |= 1 << i;
            }
        }
        q = (u16 *)(p + (bit >> 3));
        v = *q & ~(0xfff << shift);
        *q = v | r << shift;
    }
}

static void draw(int x, int y, int c, int inverse)
{
    u8 *p = line(y);
    u32 flip = inverse != t.screen_inverse ? 0xfff : 0;

    for (int i = 0; i < CH; i++, p += stride()) {
        put_bits(p, x, (font[c][i][0] << 4 | font[c][i][1] >> 4) ^ flip);
    }
}

static void cursor(void)
{
    u8 *p = line(screen_y);

    for (int i = 0; i < CH; i++, p += stride()) {
        if (color()) {
            for (int k = 0; k < 3; k++) {
                ((u32 *)(p + screen_x * CW))[k] ^= 0xffffffff;
            }
        } else {
            int bit = screen_x * CW;

            *(u16 *)(p + (bit >> 3)) ^= 0xfff << (bit & 7);
        }
    }
}

static int row_bytes(void)
{
    return color() ? COLS * CW : COLS * CW / 8;
}

static void clear_rows(int from, int to)
{
    for (u8 *p = line(from); p < line(to); p += stride()) {
        memset(p, t.screen_inverse ? 0xff : 0, row_bytes());
    }
}

/* move rows from..ROWS-1 up (n > 0) or down (n < 0) */
static void scroll(int from, int n)
{
    int rows = ROWS - from, lines;

    if (n >= rows || -n >= rows) {
        clear_rows(from, ROWS);
        return;
    }
    lines = (rows - (n > 0 ? n : -n)) * CH;
    if (n > 0) {
        u8 *d = line(from), *s = line(from + n);

        for (int i = 0; i < lines; i++, d += stride(), s += stride()) {
            memcpy(d, s, row_bytes());
        }
        clear_rows(ROWS - n, ROWS);
    } else {
        u8 *d = line(ROWS) - stride(), *s = line(ROWS + n) - stride();

        for (int i = 0; i < lines; i++, d -= stride(), s -= stride()) {
            memcpy(d, s, row_bytes());
        }
        clear_rows(from, from - n);
    }
}

static void clear_cells(int y, int from, int to)
{
    for (int x = from; x < to; x++) {
        draw(x, y, ' ', 0);
    }
}

/* move the characters of the cursor's line from x on by n places */
static void shift_cells(int n)
{
    int unit = color() ? 1 : 0;
    u8 *p = line(screen_y);

    if (n >= COLS - screen_x || -n >= COLS - screen_x) {
        clear_cells(screen_y, screen_x, COLS);
        return;
    }
    for (int i = 0; i < CH; i++, p += stride()) {
        int count = COLS - screen_x - (n > 0 ? n : -n);

        for (int k = 0; k < count; k++) {
            int to = n > 0 ? COLS - 1 - k : screen_x + k, from = to - n;
            u32 bits = 0;

            for (int b = 0; b < CW; b++) {
                int px = from * CW + b;
                int on = unit ? p[px] & 1 : p[px >> 3] >> (px & 7) & 1;

                bits = bits << 1 | on;
            }
            put_bits(p, to, bits);
        }
    }
    if (n > 0) {
        clear_cells(screen_y, screen_x, screen_x + n);
    } else {
        clear_cells(screen_y, COLS + n, COLS);
    }
}

static void newline(void)
{
    if (screen_y < ROWS - 1) {
        screen_y++;
    } else {
        int n = t.nscroll ? t.nscroll : 1;

        scroll(0, n);
        screen_y -= n - 1;
    }
}

static int clamp(int v, int max)
{
    return v < 0 ? 0 : v > max ? max : v;
}

static void sequence(int c)
{
    int n = t.param[0] ? t.param[0] : 1;

    switch (c) {
    case '@':
        shift_cells(n);
        break;
    case 'A':
        screen_y = clamp(screen_y - n, ROWS - 1);
        break;
    case 'B':
        screen_y = clamp(screen_y + n, ROWS - 1);
        break;
    case 'C':
        screen_x = clamp(screen_x + n, COLS - 1);
        break;
    case 'D':
        screen_x = clamp(screen_x - n, COLS - 1);
        break;
    case 'E':
        screen_x = 0;
        screen_y = clamp(screen_y + n, ROWS - 1);
        break;
    case 'H':
    case 'f':
        screen_y = clamp(n - 1, ROWS - 1);
        screen_x = clamp((t.param[1] ? t.param[1] : 1) - 1, COLS - 1);
        break;
    case 'J':
        clear_cells(screen_y, screen_x, COLS);
        clear_rows(screen_y + 1, ROWS);
        break;
    case 'K':
        clear_cells(screen_y, screen_x, COLS);
        break;
    case 'L':
        scroll(screen_y, -n);
        break;
    case 'M':
        scroll(screen_y, n);
        break;
    case 'P':
        shift_cells(-n);
        break;
    case 'm':
        t.inverse = t.param[0] != 0;
        break;
    case 'p':
        t.screen_inverse = 0;
        break;
    case 'q':
        t.screen_inverse = 1;
        break;
    case 'r':
        t.nscroll = clamp(t.param[0], ROWS);
        break;
    case 's':
        t.inverse = t.screen_inverse = t.nscroll = 0;
        break;
    }
}

static void output(int c)
{
    c &= 0x7f;
    if (t.esc == 1) {
        t.esc = c == '[' ? 2 : 0;
        t.nparam = 0;
        t.param[0] = t.param[1] = 0;
        return;
    }
    if (t.esc == 2) {
        if (c >= '0' && c <= '9') {
            t.param[t.nparam] = t.param[t.nparam] * 10 + c - '0';
        } else if (c == ';') {
            if (t.nparam < (int)ARRAY_SIZE(t.param) - 1) {
                t.param[++t.nparam] = 0;
            }
        } else {
            t.esc = 0;
            sequence(c);
        }
        return;
    }
    switch (c) {
    case 0x08:
        if (screen_x) {
            screen_x--;
        }
        break;
    case '\t':
        screen_x = clamp((screen_x + 8) & ~7, COLS - 1);
        break;
    case '\n':
        newline();
        break;
    case 0x0b:
        if (screen_y) {
            screen_y--;
        }
        break;
    case 0x0c:
        clear_rows(0, ROWS);
        screen_x = screen_y = 0;
        break;
    case '\r':
        screen_x = 0;
        break;
    case 0x1b:
        t.esc = 1;
        break;
    default:
        if (c >= ' ' && c < 0x7f) {
            draw(screen_x, screen_y, c, t.inverse);
            if (++screen_x == COLS) {
                screen_x = 0;
                newline();
            }
        }
        break;
    }
}

void fwritestr(const char *s, int len, int addr)
{
    if (!fb_there) {
        return;
    }
    cursor();
    while (len-- > 0) {
        output(*s++);
    }
    cursor();
}

void screen_init(void)
{
    R32(V_COLOR) = 0x5a0ff0a5;
    if (R32(V_COLOR) == 0x5a0ff0a5) {
        fb_address = V_COLOR;
        fb_type = 6;                    /* cgthree */
        R32(V_FBREGS + 0x10) = 0;       /* 0 is white, the rest is black */
        for (int i = 0; i < 256 * 3; i++) {
            R32(V_FBREGS + 0x14) = i < 3 ? 0xff : 0;
        }
    } else {
        R32(V_MONO) = 0x5a0ff0a5;
        if (R32(V_MONO) != 0x5a0ff0a5) {
            return;
        }
        fb_address = V_MONO;
        fb_type = 2;                    /* bwtwo */
    }
    fb_there = 1;
    t.inverse = t.screen_inverse = t.nscroll = t.esc = 0;
    screen_x = screen_y = 0;
    memset((void *)fb_address, 0, stride() * HEIGHT);
    cursor();
    R32(V_FBREGS) = 3;                  /* video on, keyboard interrupts on */
}
