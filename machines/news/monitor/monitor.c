/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NWS-4000 monitor
 *
 * The monitor ROM of Sony's NWS-4000 is lost. This one does what NEWS-OS
 * needs from it: it loads the boot block of a disk, gives it and the kernel
 * the tables of the machine, and answers their calls ("apcall"). Written
 * from the interface that the programs of NEWS-OS and NetBSD use; nothing
 * of Sony's is in it.
 */

#include "monitor.h"

#define SCC_CONTROL     REG(0x1e950000)
#define SCC_DATA        REG(0x1e950004)
#define SCC_RX          0x01
#define SCC_TX_EMPTY    0x04
#define SCC_BAUD        30              /* 9600 */

#define DIP_SWITCHES    REG(0x1f3d0000)
#define RAM_SIZE        REG(0x1f3d0004)
#define POWER           REG(0x1f4c0000)
#define POWER_OFF       0
#define POWER_RESET     2
#define COUNTER         REG(0x1f900020)
#define CLOCK(n)        REG(0x1fb17fe0 + (n) * 4)
#define LEDS            REG(0x1fb30004)

#define LOAD_ADDRESS    0xa0001000
#define BOOT_SIZE       8192

/* howto, for the kernel */
#define HOWTO_ASK       0x00000001
#define HOWTO_SINGLE    0x00000002

#define EINVAL_         22

uint32_t ram_size;
static int error_number;

/* ---- strings ------------------------------------------------------------ */

size_t str_len(const char *s)
{
    const char *p = s;

    while (*p) {
        p++;
    }
    return p - s;
}

int str_ncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b || !*a) {
            return (uint8_t)*a - (uint8_t)*b;
        }
    }
    return 0;
}

int str_cmp(const char *a, const char *b)
{
    return str_ncmp(a, b, -1);
}

void *memcpy(void *to, const void *from, size_t n)
{
    uint8_t *t = to;
    const uint8_t *f = from;

    if (!(((uint32_t)to | (uint32_t)from) & 3)) {
        for (; n >= 4; n -= 4, t += 4, f += 4) {
            *(uint32_t *)t = *(const uint32_t *)f;
        }
    }
    while (n--) {
        *t++ = *f++;
    }
    return to;
}

void *memmove(void *to, const void *from, size_t n)
{
    int size = ((uint32_t)to | (uint32_t)from | n) & 3 ? 1 : 4;

    if ((uint32_t)to - (uint32_t)from >= n) {
        return memcpy(to, from, n);
    }
    while (n) {
        n -= size;
        if (size == 4) {
            *(uint32_t *)((char *)to + n) =
                *(const uint32_t *)((const char *)from + n);
        } else {
            ((char *)to)[n] = ((const char *)from)[n];
        }
    }
    return to;
}

void *memset(void *p, int c, size_t n)
{
    uint8_t *t = p;

    for (; n && ((uint32_t)t & 3); n--) {
        *t++ = c;
    }
    for (; n >= 4; n -= 4, t += 4) {
        *(uint32_t *)t = (c & 0xff) * 0x01010101;
    }
    while (n--) {
        *t++ = c;
    }
    return p;
}

uint32_t number(const char *s, const char **end, int base)
{
    uint32_t val = 0;

    if (s[0] == '0' && (s[1] | 0x20) == 'x' && base != 10) {
        s += 2;
        base = 16;
    }
    for (;; s++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' :
                (*s | 0x20) >= 'a' && (*s | 0x20) <= 'f' ? (*s | 0x20) - 'a' + 10
                                                         : 99;

        if (d >= (base ?: 10)) {
            break;
        }
        val = val * (base ?: 10) + d;
    }
    if (end) {
        *end = s;
    }
    return val;
}

/* ---- console ------------------------------------------------------------ */

static void serial_init(void)
{
    static const uint8_t setup[] = {
        9, 0x80,                        /* reset the port */
        4, 0x44,                        /* x16, 1 stop bit */
        3, 0xc0, 5, 0xe2,               /* 8 bits */
        11, 0x50,                       /* clocks from the generator */
        12, SCC_BAUD, 13, 0,
        14, 0x03,                       /* generator on */
        3, 0xc1, 5, 0xea,               /* receive, send */
    };
    unsigned i;

    for (i = 0; i < sizeof(setup); i++) {
        SCC_CONTROL = setup[i];
    }
}

/* The screen and the keyboard, or serial port A */
static int screen;

static void console_init(void)
{
    screen = DIP_SWITCHES & DIP_CONSOLE_BM;
    serial_init();
    if (screen) {
        screen_init();
        keyboard_init();
    }
}

void put_char(int c)
{
    if (c == '\n') {
        put_char('\r');
    }
    if (screen) {
        screen_put(c);
        return;
    }
    while (!(SCC_CONTROL & SCC_TX_EMPTY)) {
    }
    SCC_DATA = c;
}

static int next_char;                   /* one that was read too early */

int char_waits(void)
{
    if (next_char) {
        return next_char;
    }
    if (screen) {
        next_char = keyboard_read();
    } else if (SCC_CONTROL & SCC_RX) {
        next_char = SCC_DATA & 0x7f;
    }
    return next_char;
}

int get_char(void)
{
    int c;

    while (!char_waits()) {
    }
    c = next_char;
    next_char = 0;
    return c == '\r' ? '\n' : c;
}

static int read_line(char *line, int size)
{
    int n = 0, c;

    for (;;) {
        c = get_char();
        if (c == '\n') {
            break;
        }
        if (c == 8 || c == 0x7f) {
            if (n) {
                n--;
                print("\b \b");
            }
        } else if (c == 0x15) {         /* ^U */
            for (; n; n--) {
                print("\b \b");
            }
        } else if (c >= ' ' && n < size - 1) {
            line[n++] = c;
            put_char(c);
        }
    }
    put_char('\n');
    line[n] = 0;
    return n;
}

/* ---- printf ------------------------------------------------------------- */

static int format_to(void (*out)(int c, void *arg), void *arg,
                     const char *fmt, va_list ap)
{
    int count = 0;

    for (; *fmt; fmt++) {
        char digits[12];
        const char *s;
        int width = 0, len, left = 0, zero = 0, precision = -1, base = 10;
        uint32_t val;

        if (*fmt != '%') {
            out(*fmt, arg);
            count++;
            continue;
        }
        for (fmt++; *fmt == '-' || *fmt == '0' || *fmt == '#'; fmt++) {
            left |= *fmt == '-';
            zero |= *fmt == '0';
        }
        if (*fmt == '*') {
            width = va_arg(ap, int);
            fmt++;
        } else {
            width = number(fmt, &fmt, 10);
        }
        if (*fmt == '.') {
            fmt++;
            precision = number(fmt, &fmt, 10);
        }
        while (*fmt == 'l' || *fmt == 'h') {
            fmt++;
        }
        s = digits + sizeof(digits) - 1;
        digits[sizeof(digits) - 1] = 0;
        switch (*fmt) {
        case 0:
            return count;
        case 's':
            s = va_arg(ap, const char *) ?: "(null)";
            zero = 0;
            break;
        case 'c':
            s--;
            *(char *)s = va_arg(ap, int);
            zero = 0;
            break;
        case 'd':
        case 'u':
        case 'D':
        case 'x':
        case 'X':
        case 'p':
        case 'o':
            val = va_arg(ap, uint32_t);
            base = *fmt == 'o' ? 8 : *fmt == 'x' || *fmt == 'X' ||
                   *fmt == 'p' ? 16 : 10;
            len = base == 10 && *fmt != 'u' && (int)val < 0;
            if (len) {
                val = -val;
            }
            do {
                *(char *)--s = "0123456789abcdef"[val % base];
                val /= base;
            } while (val);
            if (len) {
                *(char *)--s = '-';
            }
            break;
        default:
            s--;
            *(char *)s = *fmt;
            break;
        }
        len = str_len(s);
        if (*fmt == 's' && precision >= 0 && len > precision) {
            len = precision;
        }
        for (width -= len; !left && width > 0; width--, count++) {
            out(zero ? '0' : ' ', arg);
        }
        for (; len; len--, count++) {
            out(*s++, arg);
        }
        for (; width > 0; width--, count++) {
            out(' ', arg);
        }
    }
    return count;
}

static void out_console(int c, void *arg)
{
    put_char(c);
}

static void out_string(int c, void *arg)
{
    char **p = arg;

    *(*p)++ = c;
}

void vprint(const char *fmt, va_list ap)
{
    format_to(out_console, NULL, fmt, ap);
}

int format(char *out, const char *fmt, va_list ap)
{
    int n = format_to(out_string, &out, fmt, ap);

    *out = 0;
    return n;
}

void print(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vprint(fmt, ap);
    va_end(ap);
}

/* ---- time --------------------------------------------------------------- */

void delay_us(uint32_t us)
{
    uint32_t start = COUNTER;

    while (COUNTER - start < us) {
    }
}

static int bcd(uint32_t val)
{
    val &= 0xff;
    return (val >> 4) * 10 + (val & 0xf);
}

/* ---- environment -------------------------------------------------------- */

#define VARIABLES       32
#define VARIABLE_SIZE   64

static char variable[VARIABLES][VARIABLE_SIZE];
static char *environment[VARIABLES + 1];

static char *get_env(const char *name)
{
    size_t n = str_len(name);
    int i;

    for (i = 0; environment[i]; i++) {
        if (!str_ncmp(environment[i], name, n) && environment[i][n] == '=') {
            return environment[i] + n + 1;
        }
    }
    return NULL;
}

static int set_env(const char *name, const char *value)
{
    char *old = get_env(name);
    int i;

    if (str_len(name) + str_len(value) + 2 > VARIABLE_SIZE) {
        return -1;
    }
    if (old) {
        memcpy(old, value, str_len(value) + 1);
        return 0;
    }
    for (i = 0; environment[i]; i++) {
    }
    if (i == VARIABLES) {
        return -1;
    }
    environment[i] = variable[i];
    memcpy(variable[i], name, str_len(name));
    variable[i][str_len(name)] = '=';
    memcpy(variable[i] + str_len(name) + 1, value, str_len(value) + 1);
    return 0;
}

/* ---- calls from programs ------------------------------------------------ */

#define FD_SYSTEM       3
#define INTERRUPT       3               /* ^C */

static int raw;

static void power(int how) __attribute__((noreturn));

static void power(int how)
{
    POWER = how;
    for (;;) {
    }
}

/* how: 8 stay in the monitor, 80 power off, else start again */
static void leave(int how) __attribute__((noreturn));

static void leave(int how)
{
    if (how & 0x80) {
        power(POWER_OFF);
    }
    if (how & 0x08) {
        restart(0);
    }
    power(POWER_RESET);
}

static int console_write(const char *s, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        put_char(s[i]);
    }
    return n;
}

static int console_read(char *s, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        s[i] = get_char();
        if (raw) {
            return i + 1;
        }
        put_char(s[i]);
        if (s[i] == '\n') {
            return i + 1;
        }
    }
    return n;
}

static int control(int fd, uint32_t request, uint32_t *arg)
{
    uint32_t rows = 24, columns = 80;

    if (screen) {
        screen_size(&rows, &columns);
    }
    switch (request) {
    case 3000:                          /* does a character wait? */
        *arg = !!char_waits();
        return 0;
    case 3001:                          /* is it ^C? */
        *arg = char_waits() == INTERRUPT;
        if (*arg) {
            get_char();
        }
        return 0;
    case 3002:                          /* characters without echo */
        raw = *arg;
        return 0;
    case 3003:
        *arg = rows;
        return 0;
    case 3004:
        *arg = columns;
        return 0;
    case 3105:                          /* move lines 10 to 11 up or down */
    case 3106:
        if (!screen) {
            return -EINVAL_;
        }
        screen_scroll(arg[10], arg[11], request == 3105);
        return 0;
    case 3107:                          /* the letters of the screen */
        if (!screen) {
            return -EINVAL_;
        }
        screen_geometry(arg);
        return 0;
    case 3205:
        leave((uint32_t)arg);
    case 9000:                          /* asked at boot, can do without */
        return -EINVAL_;
    case 9311 ... 9312:                 /* the power supply: good */
        *arg = 0;
        return 0;
    }
    print("monitor: ioctl %d, %d is unknown\n", fd, request);
    return -EINVAL_;
}

static int result(int val)
{
    if (val < 0) {
        error_number = -val;
        return -1;
    }
    return val;
}

static int apcall(int function, ...)
{
    uint32_t a, b, c;
    va_list ap;
    int val = 0;

    va_start(ap, function);
    if (function == 1101 || function == 2012) {
        const char *fmt = va_arg(ap, const char *);

        vprint(fmt, ap);
        return 0;
    }
    if (function == 1104) {
        char *out = va_arg(ap, char *);
        const char *fmt = va_arg(ap, const char *);

        return format(out, fmt, ap);
    }
    if (function == 2001) {
        const char *fmt = va_arg(ap, const char *);

        print("panic: ");
        vprint(fmt, ap);
        restart(1);
    }
    a = va_arg(ap, uint32_t);
    b = va_arg(ap, uint32_t);
    c = va_arg(ap, uint32_t);
    va_end(ap);

    switch (function) {
    case 1:                             /* exit */
        leave(a);
    case 3:
        return a <= 2 ? console_read((char *)b, c)
                      : result(disk_read(a, (void *)b, c));
    case 4:
        return a <= 2 ? console_write((const char *)b, c) : result(-EBADF_);
    case 5:
        return result(disk_open((const char *)a));
    case 6:
        return a <= FD_SYSTEM ? 0 : result(disk_close(a));
    case 19:
        return result(disk_seek(a, b, c));
    case 54:
        return result(control(a, b, (uint32_t *)c));
    case 1003:
        return probe(a, b);
    case 1004:
        return (int)get_env((const char *)a);
    case 1005:
        return set_env((const char *)a, (const char *)b);
    case 1006:                          /* caches: an emulator has none */
        return 0;
    case 1007:
        delay_us(a * 1000000);
        return 0;
    case 1008:
        delay_us(a);
        return 0;
    case 1009:
        return a >= 0xfff00000 ? PHYS(a) : a & 0x1fffffff;
    case 1105:                          /* bcopy; it may overlap */
        memmove((void *)b, (void *)a, c);
        return 0;
    case 1106:
        for (; c && !val; c--) {
            val = *(uint8_t *)a++ - *(uint8_t *)b++;
        }
        return !!val;
    case 1107:
        memset((void *)a, 0, b);
        return 0;
    case 2002:
        return DIP_SWITCHES;
    case 2003:
        memcpy((void *)a, (void *)b, str_len((char *)b) + 1);
        return a;
    case 2004:
        memcpy((char *)a + str_len((char *)a), (void *)b,
               str_len((char *)b) + 1);
        return a;
    case 2005:
        return str_cmp((char *)a, (char *)b);
    case 2006:
        return str_len((char *)a);
    case 2009:
        return str_ncmp((char *)a, (char *)b, c);
    case 2010:
        return number((char *)a, (const char **)b, c);
    }
    print("monitor: call %d(%x, %x, %x) is unknown\n", function, a, b, c);
    return -1;
}

void trap(uint32_t cause, uint32_t epc, uint32_t address, uint32_t sp,
          uint32_t ra)
{
    print("\nexception %d at %08x, address %08x, sp %08x, ra %08x\n",
          cause >> 2 & 31, epc, address, sp, ra);
    restart(1);
}

/* ---- commands ----------------------------------------------------------- */

#define WORDS           12

static void boot(int argc, char **argv)
{
    static char device[32], *args[WORDS + 1];
    int howto = 0, i, fd, n = 0;
    void *sysinfo;
    char *path = NULL;

    memcpy(device, "scsi(0,0)", 10);
    for (i = 1; i < argc; i++) {
        char *s = argv[i], *end;

        if (s[0] == '-' && !path) {
            for (s++; *s; s++) {
                howto |= *s == 's' ? HOWTO_SINGLE : *s == 'a' ? HOWTO_ASK : 0;
                if (*s == 'x') {
                    howto |= number(s + 1, NULL, 16);
                    break;
                }
            }
            continue;
        }
        if (!path) {
            for (end = s; *end && *end != ')'; end++) {
            }
            if (*end) {
                if (end - s + 2 > (int)sizeof(device)) {
                    break;
                }
                memset(device, 0, sizeof(device));
                memcpy(device, s, end - s + 1);
                s = end + 1;
            }
            path = s;
            if (!*s) {
                continue;
            }
        }
        args[n++] = s;
    }
    args[n] = NULL;

    fd = disk_open(device);
    if (fd < 0) {
        print("%s: no such disk\n", device);
        return;
    }
    i = disk_read(fd, (void *)LOAD_ADDRESS, BOOT_SIZE);
    disk_close(fd);
    if (i != BOOT_SIZE || !*(uint32_t *)LOAD_ADDRESS) {
        print("%s: no boot block\n", device);
        return;
    }
    sysinfo = tables_make((uint32_t)apcall, environment, screen);
    start_program(howto, device, n, args, sysinfo, LOAD_ADDRESS);
}

static void help(void)
{
    print("bo [-as] [-xHOWTO] [scsi(BUS,UNIT,PARTITION)][FILE] [WORDS]\n"
          "       boot; the unit is ten times the SCSI ID\n"
          "di     list the disks\n"
          "ev [NAME VALUE]\n"
          "       the variables for the programs\n"
          "off    switch off\n"
          "re     start again\n");
}

static void command(char *line)
{
    char *argv[WORDS];
    int argc = 0, i;

    for (;;) {
        while (*line == ' ') {
            *line++ = 0;
        }
        if (!*line || argc == WORDS) {
            break;
        }
        argv[argc++] = line;
        while (*line && *line != ' ') {
            line++;
        }
    }
    if (!argc) {
        return;
    }
    if (!str_cmp(argv[0], "bo")) {
        boot(argc, argv);
    } else if (!str_cmp(argv[0], "di")) {
        disk_list();
    } else if (!str_cmp(argv[0], "ev")) {
        if (argc > 1) {
            set_env(argv[1], argc > 2 ? argv[2] : "");
        } else {
            for (i = 0; environment[i]; i++) {
                print("%s\n", environment[i]);
            }
        }
    } else if (!str_cmp(argv[0], "off")) {
        power(POWER_OFF);
    } else if (!str_cmp(argv[0], "re")) {
        power(POWER_RESET);
    } else {
        help();
    }
}

static void commands(void) __attribute__((noreturn));

static void commands(void)
{
    static char line[128];

    for (;;) {
        print("> ");
        if (read_line(line, sizeof(line))) {
            command(line);
        }
    }
}

/* A program has ended, or crashed */
void returned(int code)
{
    raw = 0;
    console_init();
    disk_init();
    if (code) {
        print("exit %d\n", code);
    }
    commands();
}

void monitor(void)
{
    ram_size = RAM_SIZE;
    LEDS = 1;
    console_init();
    disk_init();
    set_env("machine", "news4000");
    print("\nNWS-4000 monitor of LEMU, %d MB\n"
          "%s%d-%02d-%02d %02d:%02d\n",
          ram_size >> 20, bcd(CLOCK(7)) < 70 ? "20" : "19", bcd(CLOCK(7)),
          bcd(CLOCK(6) & 0x1f), bcd(CLOCK(5) & 0x3f), bcd(CLOCK(2) & 0x3f),
          bcd(CLOCK(1)));
    disk_list();
    print("\n");
    if (DIP_SWITCHES & DIP_AUTOBOOT) {
        static char line[] = "";
        char *argv[1] = { line };

        boot(1, argv);
    }
    commands();
}
