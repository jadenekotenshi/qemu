/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NWS-4000 monitor: the screen, a Power 9100, and the keyboard
 */

#include "monitor.h"
#include "ui/vgafont.h"

/* 1280x1024 at 60 Hz, 8 bits per pixel, and letters of twice their size */
#define WIDTH           1280
#define HEIGHT          1024
#define ZOOM            2
#define CELL_WIDTH      (FONT_WIDTH * ZOOM)
#define CELL_HEIGHT     (FONT_HEIGHT * ZOOM)
#define COLUMNS         (WIDTH / CELL_WIDTH)
#define ROWS            (HEIGHT / CELL_HEIGHT)
#define LINE_SIZE       (CELL_HEIGHT * WIDTH)

#define PAPER           0
#define INK             1

#define P9100(reg)      REG(0x1a000000 + (reg))
#define PIXELS          ((uint8_t *)0xbb800000)

#define SYSCONFIG       0x004
#define INTERRUPT_ON    0x00c
#define HRZT            0x108
#define VRTT            0x120
#define SRADDR          0x134
#define SRTCTL          0x138
#define DAC(rs)         P9100(0x200 + (rs) * 4)

/* the colour chip, an RGB525 */
#define DAC_COLOR_INDEX DAC(0)
#define DAC_COLOR       DAC(1)
#define DAC_MASK        DAC(2)
#define DAC_INDEX_LOW   DAC(4)
#define DAC_INDEX_HIGH  DAC(5)
#define DAC_INDEXED     DAC(6)

static int row, column;

static void dac_set(int index, int val)
{
    DAC_INDEX_LOW = index << 16;
    DAC_INDEX_HIGH = 0;
    DAC_INDEXED = val << 16;
}

static void color(int rgb)
{
    DAC_COLOR = (rgb >> 16 & 0xff) << 16;
    DAC_COLOR = (rgb >> 8 & 0xff) << 16;
    DAC_COLOR = (rgb & 0xff) << 16;
}

static void cell(int c)
{
    const uint8_t *bits = &vgafont16[(c & 0xff) * FONT_HEIGHT];
    uint8_t *to = PIXELS + row * LINE_SIZE + column * CELL_WIDTH;
    int x, y;

    for (y = 0; y < CELL_HEIGHT; y++, to += WIDTH) {
        for (x = 0; x < CELL_WIDTH; x++) {
            int bit = bits[y / ZOOM] >> (7 - x / ZOOM) & 1;

            to[x] = bit ? INK : PAPER;
        }
    }
}

static void cursor(void)
{
    uint32_t *to = (uint32_t *)(PIXELS + row * LINE_SIZE +
                                column * CELL_WIDTH);
    int x, y;

    for (y = 0; y < CELL_HEIGHT; y++, to += WIDTH / 4) {
        for (x = 0; x < CELL_WIDTH / 4; x++) {
            to[x] ^= (PAPER ^ INK) * 0x01010101;
        }
    }
}

static void clear(int from, int rows)
{
    memset(PIXELS + from * LINE_SIZE, PAPER, rows * LINE_SIZE);
}

/* the lines top to bottom, by one line; the free line gets empty */
void screen_scroll(uint32_t top, uint32_t bottom, int up)
{
    uint8_t *from = PIXELS + top * LINE_SIZE;
    uint32_t n = (bottom - top) * LINE_SIZE;

    if (top > bottom || bottom >= ROWS) {
        return;
    }
    if (up) {
        memmove(from, from + LINE_SIZE, n);
        clear(bottom, 1);
    } else {
        memmove(from + LINE_SIZE, from, n);
        clear(top, 1);
    }
}

void screen_init(void)
{
    /* horizontal in units of 8 pixels: end, sync, start, end of the picture */
    static const uint16_t horizontal[] = { 210, 14, 45, 205 };
    static const uint16_t vertical[] = { 1066, 3, 41, 1065 };
    int i;

    P9100(INTERRUPT_ON) = 0xaa;                 /* none */
    P9100(SYSCONFIG) = 2 << 26 |                /* 8 bits per pixel */
                       6 << 20 | 4 << 17;       /* 1024 + 256 bytes a line */
    for (i = 0; i < 4; i++) {
        P9100(HRZT + i * 4) = horizontal[i];
        P9100(VRTT + i * 4) = vertical[i];
    }
    P9100(SRADDR) = 0;
    P9100(SRTCTL) = 0x20;                       /* picture on */

    dac_set(0x02, 0x01);                        /* clock from its PLL */
    dac_set(0x0a, 3);                           /* 8 bits per pixel */
    dac_set(0x30, 0);                           /* no pointer */
    dac_set(0x70, 0x40);
    dac_set(0x71, 0x45);                        /* colours of 8 bits */
    DAC_MASK = 0xff << 16;
    DAC_COLOR_INDEX = 0;
    color(0xffffff);
    color(0x000000);

    clear(0, ROWS);
    row = column = 0;
    cursor();
}

void screen_put(int c)
{
    cursor();
    switch (c) {
    case '\b':
        column -= column > 0;
        break;
    case '\t':
        column = (column | 7) + 1;
        break;
    case '\r':
        column = 0;
        break;
    case '\n':
        row++;
        break;
    default:
        if (c >= ' ') {
            cell(c);
            column++;
        }
        break;
    }
    if (column >= COLUMNS) {
        column = 0;
        row++;
    }
    if (row == ROWS) {
        row--;
        screen_scroll(0, ROWS - 1, 1);
    }
    cursor();
}

void screen_size(uint32_t *rows, uint32_t *columns)
{
    *rows = ROWS;
    *columns = COLUMNS;
}

/*
 * For NEWS-OS's own console program, consd, which continues on this screen
 * with a font of 12x24
 */
void screen_geometry(uint32_t *to)
{
    static const uint32_t geometry[16] = {
        COLUMNS, ROWS, WIDTH, HEIGHT, CELL_WIDTH, CELL_HEIGHT, 12, 24,
        (CELL_HEIGHT - 24) / 2,         /* lines above a letter */
    };

    memcpy(to, geometry, sizeof(geometry));
}

/* ---- keyboard ----------------------------------------------------------- */

#define KEYBOARD_DATA   REG(0x1fa00000)
#define KEYBOARD_STATUS REG(0x1fa00004)
#define KEYBOARD_RESET  REG(0x1fa0000c)
#define KEY_READY       2
#define KEY_UP          0x80
#define KEY_CONTROL     0x28
#define KEY_SHIFT_LEFT  0x36
#define KEY_SHIFT_RIGHT 0x42
#define KEY_CAPS        0x44

/* what the keys from 0b on type, alone and with Shift */
static const char keys[] =
    "\0331234567890-=\\\b\tqwertyuiop[]\177\0asdfghjkl;'`\n\0zxcvbnm,./\0\0"
    "\0\0\0 \0\0\0\0" "789-456+123,0\0.\n";
static const char shifted[] =
    "\033!@#$%^&*()_+|\b\tQWERTYUIOP{}\177\0ASDFGHJKL:\"~\n\0ZXCVBNM<>?\0\0"
    "\0\0\0 \0\0\0\0" "789-456+123,0\0.\n";

void keyboard_init(void)
{
    KEYBOARD_RESET = 0;
}

/* The next character, or 0 */
int keyboard_read(void)
{
    static uint8_t shift, control, caps;
    int key, down, c;

    if (!(KEYBOARD_STATUS & KEY_READY)) {
        return 0;
    }
    key = KEYBOARD_DATA & 0xff;
    down = !(key & KEY_UP);
    key &= ~KEY_UP;
    switch (key) {
    case KEY_CONTROL:
        control = down;
        return 0;
    case KEY_SHIFT_LEFT:
    case KEY_SHIFT_RIGHT:
        shift = down;
        return 0;
    case KEY_CAPS:
        caps ^= down;
        return 0;
    }
    key -= 0x0b;
    if (!down || key < 0 || key >= (int)sizeof(keys)) {
        return 0;
    }
    c = shift ? shifted[key] : keys[key];
    if (caps && (c | 0x20) >= 'a' && (c | 0x20) <= 'z') {
        c ^= 0x20;
    }
    return control ? c & 0x1f : c;
}
