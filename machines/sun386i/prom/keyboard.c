/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM: the type 4 keyboard, on channel A of the second SCC.
 */
#include "prom.h"

#define KEY_CTRL        1
#define KEY_SHIFT       2
#define KEY_CAPS        3
#define ESC             27

u8 keybid;
static u8 shift, ctrl, caps, wait_id;

static const char plain[128] = {
    [29] = ESC,
    [30] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '`',
    [43] = '\b', [46] = '/', '*', [50] = '.', [53] = '\t',
    [54] = 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 0x7f,
    [68] = '7', '8', '9', '-',
    [76] = KEY_CTRL,
    [77] = 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '\\',
    [89] = '\r', '\r', '4', '5', '6', '0', [99] = KEY_SHIFT,
    [100] = 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', KEY_SHIFT,
    '\n', '1', '2', '3', [119] = KEY_CAPS, [121] = ' ', [125] = '+',
};

static const char shifted[] = "!@#$%^&*()_+~";          /* keys 30 to 42 */

static int shift_key(int key, int c)
{
    if (key >= 30 && key <= 42) {
        return shifted[key - 30];
    }
    switch (c) {
    case '[':
        return '{';
    case ']':
        return '}';
    case ';':
        return ':';
    case '\'':
        return '"';
    case '\\':
        return '|';
    }
    if (key >= 107 && key <= 109) {
        return "<>?"[key - 107];
    }
    return c;
}

void initgetkey(void)
{
    shift = ctrl = caps = wait_id = 0;
}

/* The next character, or -1 */
int getkey(void)
{
    int key, c, up;

    while (R8(V_KEYBOARD + 8) & 1) {
        key = R8(V_KEYBOARD + 12);
        if (key == 0xff) {                      /* it was reset: the ID */
            wait_id = 1;
            continue;
        }
        if (wait_id) {
            keybid = key;
            wait_id = 0;
            continue;
        }
        up = key & 0x80;
        key &= 0x7f;
        c = plain[key];
        switch (c) {
        case KEY_CTRL:
            ctrl = !up;
            continue;
        case KEY_SHIFT:
            shift = !up;
            continue;
        case KEY_CAPS:
            if (!up) {
                caps = !caps;
            }
            continue;
        }
        if (up || !c) {
            continue;
        }
        if (shift) {
            c = shift_key(key, c);
        }
        if ((shift || caps) && c >= 'a' && c <= 'z') {
            c -= 'a' - 'A';
        }
        if (ctrl && c >= '@') {
            c &= 0x1f;
        }
        return c;
    }
    return -1;
}
