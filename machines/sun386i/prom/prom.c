/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM for LEMU.
 *
 * No dump of Sun's PROM is known.  This one is written from Sun's headers in
 * the SunOS 4.0.1 Developer's Toolkit (mon/sunromvec.h, mon/bootparam.h,
 * sun386/cpu.h) and from what the boot block, /boot and the kernel ask of it.
 * It loads their boot block, unchanged, and serves the vector table at
 * 0xfffe0000.
 */
#include "prom.h"

#define VERSION         "LEMU PROM 1.0 for Sun386i"
#define TICK_MS         10
#define TIMER_HZ        1193182
#define SAVED_MAGIC     0x36383353      /* "S386" */
#define IDT_ENTRIES     256

#define PDIR            0x14000         /* physical: Sun's sun386/cpu.h */
#define PTES            0x15000
#define TOP_PTES        0x16000
#define RAM_PTES        0x0c000
#define RAM_TABLES      8               /* 32 MB */

typedef __builtin_va_list va_list;
#define va_start        __builtin_va_start
#define va_arg          __builtin_va_arg
#define va_end          __builtin_va_end

/* What the vector table points to */
int nmiclock, v_interrupt_word;
struct bootparam bootparam;
u8 insource, outsink;
static struct bootparam *bootparam_ptr;
static u32 memorysize, memoryavail, translation;
static u8 echo, keyrtick, leds;
static int keyrinit;
static u32 resetaddr, resetmap;
static u8 *memorybitmap;
static void (*vector_cmd)(int, char *);
static u8 linebuf[80], *lineptr;
static int linesize;
static u32 keybuf[4];
static char *fontptr;

static struct {
    u16 limit, base_low, base_high;
} idtr;
static struct {
    u16 low, sel, type, high;
} idt[IDT_ENTRIES];
static int in_kernel;

struct saved {                          /* outlives a reset */
    u32 magic;
    char boot[100];
};
#define saved ((volatile struct saved *)V_SAVED)

/* ---- before paging: no variables ---- */

static inline void zero_ram(u32 from, u32 to)
{
    u32 longs = (to - from) / 4;

    __asm__ volatile("rep stosl" : "+D"(from), "+c"(longs) : "a"(0)
                     : "memory");
}

u32 early(void)
{
    static const struct {
        u32 virt, phys, pages;
    } map[] = {
        { 0xffcc0000, 0x00340000, 0x40 },       /* DMA memory */
        { 0xffd00000, 0xa0200000, 0x100 },      /* frame buffers */
        { 0xffe00000, 0xa0400000, 0x100 },
        { 0xfff00000, 0xfe000000, 1 },          /* ID PROM */
        { 0xfff01000, 0xfd000000, 1 },          /* NVRAM */
        { 0xfff02000, 0xfc000000, 1 },          /* serial ports */
        { 0xfff03000, 0xfb000000, 1 },          /* SCSI */
        { 0xfff04000, 0xfa000000, 1 },          /* diagnostic registers */
        { 0xfff05000, 0xf9000000, 1 },
        { 0xfff06000, 0xf8000000, 1 },          /* system control */
        { 0xfff07000, 0xd0000000, 1 },          /* Ethernet */
        { 0xfff08000, 0xc0000000, 16 },         /* Weitek */
        { 0xfff18000, 0xb0000000, 1 },          /* 82380 */
        { 0xfff19000, 0xa0000000, 1 },          /* keyboard, fb registers */
        { 0xfff1a000, 0x00380000, 0x80 },       /* device memory */
        { 0xfff9a000, 0xf0000000, 1 },          /* memory slots */
        { 0xfff9b000, 0xf2000000, 1 },
        { 0xfff9c000, 0xf4000000, 1 },
        { 0xfff9d000, 0xf6000000, 1 },
        { 0xfff9f000, PDIR, 1 },
        { 0xfffa0000, PTES, 2 },
        { 0xfffd0000, 0x00000000, 5 },          /* our variables */
        { 0xfffe0000, 0xfffe0000, 0x20 },       /* this PROM */
    };
    u32 size, i, k;

    /* at least 4 MB; the last bytes of each further megabyte */
    for (size = 4 << 20; size < 64 << 20; size += 1 << 20) {
        volatile u32 *p = (volatile u32 *)(size + (1 << 20) - 4);

        *p = 0x55aa1234;
        if (*p != 0x55aa1234) {
            break;
        }
        *p = ~0x55aa1234;
        if (*p != ~0x55aa1234u) {
            break;
        }
    }

    /* SunOS trusts the memory test to leave zeros, also after a reboot */
    zero_ram(0x5000, size);                     /* the stack is below */
    for (i = 0; i < RAM_TABLES * 1024; i++) {
        ((volatile u32 *)RAM_PTES)[i] = i << 12 | 3;
    }
    for (i = 0; i < RAM_TABLES; i++) {
        ((volatile u32 *)PDIR)[i] = (RAM_PTES + (i << 12)) | 3;
    }
    ((volatile u32 *)PDIR)[1022] = PTES | 3;
    ((volatile u32 *)PDIR)[1023] = TOP_PTES | 3;
    for (i = 0; i < ARRAY_SIZE(map); i++) {
        for (k = 0; k < map[i].pages; k++) {
            ((volatile u32 *)TOP_PTES)[((map[i].virt >> 12) & 1023) + k] =
                (map[i].phys + (k << 12)) | 3;
        }
    }
    return size;
}

/* ---- library ---- */

int strlen(const char *s)
{
    int n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

void *memcpy(void *d, const void *s, unsigned n)
{
    void *p = d;
    unsigned longs = n / 4;

    __asm__ volatile("rep movsl" : "+D"(p), "+S"(s), "+c"(longs) : : "memory");
    n &= 3;
    __asm__ volatile("rep movsb" : "+D"(p), "+S"(s), "+c"(n) : : "memory");
    return d;
}

void *memset(void *d, int c, unsigned n)
{
    void *p = d;
    unsigned longs = n / 4;

    c &= 0xff;
    c |= c << 8;
    c |= c << 16;
    __asm__ volatile("rep stosl" : "+D"(p), "+c"(longs) : "a"(c) : "memory");
    n &= 3;
    __asm__ volatile("rep stosb" : "+D"(p), "+c"(n) : "a"(c) : "memory");
    return d;
}

/* ---- the serial ports ---- */

static void scc_init(u32 ctrl, int divisor)
{
    const u8 regs[][2] = {
        { 9, ctrl & 8 ? 0x80 : 0x40 }, { 4, 0x44 }, { 3, 0xc0 }, { 5, 0xe2 },
        { 11, 0x50 }, { 12, divisor }, { 13, 0 }, { 14, 3 }, { 3, 0xc1 },
        { 5, 0xea }, { 15, 0 }, { 0, 0x10 }, { 0, 0x10 }, { 1, 0 },
    };

    (void)R8(ctrl);
    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
        R8(ctrl) = regs[i][0];
        R8(ctrl) = regs[i][1];
    }
}

/* the port of ttya (1) or ttyb (2) */
static u32 serial_port(int n)
{
    return V_SERIAL + (n == 1 ? 8 : 0);
}

static int serial_putc(int n, int c)
{
    u32 port = serial_port(n);

    for (int i = 0; !(R8(port) & 4); i++) {
        if (i > 1000000) {
            return -1;
        }
    }
    R8(port + 4) = c;
    return 0;
}

static int serial_getc(int n)
{
    u32 port = serial_port(n);

    return R8(port) & 1 ? R8(port + 4) & 0x7f : -1;
}

/* ---- the console ---- */

static void put1(int c)
{
    char s = c;

    if (outsink == 1 || outsink == 2) {
        serial_putc(outsink, c);
    } else {
        fwritestr(&s, 1, fb_address);
    }
}

void putchar(int c)
{
    c &= 0xff;
    if (c == '\n') {
        put1('\r');
    }
    put1(c);
}

static int mayput(int c)
{
    putchar(c);
    return 0;
}

static void fwritechar(int c)
{
    char s = c;

    fwritestr(&s, 1, fb_address);
}

int mayget(void)
{
    return insource == 1 || insource == 2 ? serial_getc(insource) : getkey();
}

static int getchar(void)
{
    int c;

    while ((c = mayget()) < 0) {
        /* wait */
    }
    if (c == '\r') {
        c = '\n';
    }
    if (echo) {
        putchar(c);
    }
    return c;
}

static void putnum(u32 v, unsigned base, int width, int zero, int sign)
{
    char buf[36];
    int n = 0;

    do {
        buf[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    if (sign && zero) {
        putchar('-');
    }
    while (n + sign < width) {
        putchar(zero ? '0' : ' ');
        width--;
    }
    if (sign && !zero) {
        putchar('-');
    }
    while (n) {
        putchar(buf[--n]);
    }
}

int printf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    for (; *fmt; fmt++) {
        int width = 0, zero = 0, v;
        const char *s;

        if (*fmt != '%') {
            putchar(*fmt);
            continue;
        }
        fmt++;
        if (*fmt == '0') {
            zero = 1;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + *fmt++ - '0';
        }
        while (*fmt == 'l') {
            fmt++;
        }
        switch (*fmt) {
        case 'd':
        case 'D':
            v = va_arg(ap, int);
            putnum(v < 0 ? -v : v, 10, width, zero, v < 0);
            break;
        case 'u':
        case 'U':
            putnum(va_arg(ap, u32), 10, width, zero, 0);
            break;
        case 'x':
        case 'X':
        case 'p':
            putnum(va_arg(ap, u32), 16, width, zero, 0);
            break;
        case 'o':
        case 'O':
            putnum(va_arg(ap, u32), 8, width, zero, 0);
            break;
        case 'c':
            putchar(va_arg(ap, int));
            break;
        case 's':
            s = va_arg(ap, const char *);
            if (!s) {
                s = "(null)";
            }
            for (width -= strlen(s); width > 0; width--) {
                putchar(' ');
            }
            while (*s) {
                putchar(*s++);
            }
            break;
        case 0:
            fmt--;
            break;
        default:
            putchar(*fmt);
            break;
        }
    }
    va_end(ap);
    return 0;
}

static void printhex(u32 v, int digits)
{
    putnum(v, 16, digits, 1, 0);
}

/* ---- command lines ---- */

static void idle_wait(void);

static void prompt_line(const char *prompt)
{
    int n = 0, c;

    printf("%s", prompt);
    for (;;) {
        while ((c = mayget()) < 0) {
            idle_wait();
        }
        if (c == '\r' || c == '\n') {
            break;
        }
        if ((c == '\b' || c == 0x7f) && n) {
            printf("\b \b");
            n--;
        } else if (c == 0x15) {                 /* ^U */
            for (; n; n--) {
                printf("\b \b");
            }
        } else if (c >= ' ' && c < 0x7f && n < (int)sizeof(linebuf) - 1) {
            putchar(c);
            linebuf[n++] = c;
        }
    }
    putchar('\n');
    linebuf[n] = 0;
    lineptr = linebuf;
    linesize = n;
}

static void getline(int unused)
{
    prompt_line("");
}

static int getone(void)
{
    return *lineptr ? *lineptr++ : '\r';
}

static int peekchar(void)
{
    return *lineptr ? *lineptr : '\r';
}

static int hexdigit(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int getnum(void)
{
    int v = 0, d;

    while ((d = hexdigit(peekchar())) >= 0) {
        v = v << 4 | d;
        getone();
    }
    return v;
}

static void skip_blanks(void)
{
    while (*lineptr == ' ') {
        lineptr++;
    }
}

/* ---- interrupts ---- */

/* SunOS calls it too, when a clock runs for the PROM */
void tickhand(void)
{
    nmiclock += TICK_MS;
}

static void start_timer(void)
{
    R8(V_82380 + 0x47) = 0x34;                  /* timer 3: IRQ 0 */
    R8(V_82380 + 0x44) = (TIMER_HZ * TICK_MS / 1000) & 0xff;
    R8(V_82380 + 0x44) = (TIMER_HZ * TICK_MS / 1000) >> 8;
    R8(V_82380 + 0x61) = 0x40;
}

#define IMR_A           0x31
#define IMR_B           0x21
#define IMR_C           0xa1

/* The three banks, each input with its own vector; only the clock is on */
void pic_init(void)
{
    static const struct {
        u8 port, vector;
    } bank[3] = {
        { 0x30, 0x38 }, { 0x20, 0x28 }, { 0xa0, 0xa8 },
    };

    for (int b = 0; b < 3; b++) {
        u32 p = V_82380 + bank[b].port;

        R8(p) = 0x13;
        R8(p + 1) = 0;
        R8(p + 1) = 0x02;                       /* automatic EOI */
        R8(p) = 0x0b;
        (void)R8(p + 2);                        /* clears IRQ 1.5 */
        R8(p + 1) = 0xff;
        for (int i = 0; i < 8; i++) {
            R8(V_82380 + bank[b].vector + i) = bank[b].vector + i;
        }
    }
    R8(V_82380 + IMR_A) = 0xfe;
}

static void set_gate(int n, void (*f)(void))
{
    u16 cs;

    __asm__("movw %%cs, %0" : "=r"(cs));
    idt[n].low = (u32)f;
    idt[n].sel = cs;
    idt[n].type = 0x8e00;
    idt[n].high = (u32)f >> 16;
}

/* Our own interrupt table.  /boot copies it and adds its own trap, 0xff */
static void idt_load(void)
{
    for (int i = 0; i < IDT_ENTRIES; i++) {
        set_gate(i, i < (int)ARRAY_SIZE(trap_table) ? trap_table[i]
                                                    : isr_none);
    }
    set_gate(0x38, isr_clock);
    set_gate(0x2e, isr_floppy);
    idtr.limit = sizeof(idt) - 1;
    idtr.base_low = (u32)idt;
    idtr.base_high = (u32)idt >> 16;
    __asm__ volatile("lidt %0" : : "m"(idtr));
}

/* With our own table and clock: stop until something comes */
static void idle_wait(void)
{
    __asm__ volatile("sti; hlt; cli");
}

void delay(int ms)
{
    int end = nmiclock + ms;

    while (nmiclock - end < 0) {
        idle_wait();
    }
    __asm__ volatile("sti");
}

/* ---- starting over, and booting ---- */

static void copy_string(volatile char *d, const char *s, int size)
{
    while (--size && s && *s) {
        *d++ = *s++;
    }
    *d = 0;
}

static void machine_reset(void)
{
    for (;;) {
        R8(V_82380 + 0x64) = 0xf0;
        __asm__ volatile("cli; hlt");
    }
}

/* The reset makes all devices quiet; then the PROM boots s */
static void boot_me(const char *s)
{
    copy_string(saved->boot, s, sizeof(saved->boot));
    saved->magic = SAVED_MAGIC;
    machine_reset();
}

static int is_boot_block(const volatile u8 *p)
{
    return p[0] == 0xfa && p[1] == 0xfc;        /* cli; cld */
}

/* Read the boot block of a device.  0 if it has one */
static int load(const char *dev, int unit)
{
    volatile u8 *p = (volatile u8 *)V_DMAMEM;
    int len = BOOT_SECTORS * 512, s = -1;

    p[0] = 0;
    if (dev[0] == 's' && dev[1] == 'd') {
        s = scsi_boot_read(unit & 7, (unit >> 4) & 3, DMA_PHYS, len);
    } else if (dev[0] == 'f' && dev[1] == 'd') {
        s = floppy_boot_read(unit & 1, DMA_PHYS, len);
    }
    if (s || !is_boot_block(p)) {
        return -1;
    }
    memcpy((void *)BOOT_ADDR, (const void *)p, len);
    return 0;
}

static int add_string(int at, const char *s, int len, int arg)
{
    char *d = bootparam.strings + at;

    bootparam.argv[arg] = d;
    while (len-- && at < (int)sizeof(bootparam.strings) - 1) {
        bootparam.strings[at++] = *s++;
    }
    bootparam.strings[at++] = 0;
    return at;
}

/* boot DEV(c,u,p)FILE FLAGS; 0 for dev means the first that can boot */
static void boot(const char *dev, int ctlr, int unit, int part,
                 const char *file, const char *flags)
{
    static const struct {
        char dev[3];
        u8 unit;
    } order[] = {
        { "fd", 0 }, { "sd", 2 }, { "sd", 0 }, { "sd", 1 }, { "sd", 3 },
        { "sd", 4 }, { "sd", 5 }, { "sd", 6 },
    };
    char name[24];
    int n, at, i;

    if (!dev) {
        for (i = 0; ; i++) {
            if (i == ARRAY_SIZE(order)) {
                printf("No disk with a boot block.\n");
                return;
            }
            if (!load(order[i].dev, order[i].unit)) {
                break;
            }
        }
        dev = order[i].dev;
        unit = order[i].unit;
    } else if (load(dev, unit)) {
        printf("%c%c(%x,%x,%x): no boot block.\n", dev[0], dev[1], ctlr, unit,
               part);
        return;
    }

    memset(&bootparam, 0, sizeof(bootparam));
    n = 0;
    name[n++] = dev[0];
    name[n++] = dev[1];
    name[n++] = '(';
    name[n++] = "0123456789abcdef"[ctlr & 15];
    name[n++] = ',';
    if (unit > 15) {
        name[n++] = "0123456789abcdef"[unit >> 4 & 15];
    }
    name[n++] = "0123456789abcdef"[unit & 15];
    name[n++] = ',';
    name[n++] = "0123456789abcdef"[part & 15];
    name[n++] = ')';
    at = add_string(0, name, n, 0) - 1;         /* and the file, no gap */
    bootparam.name = bootparam.strings + at;
    for (n = 0; file && file[n] && file[n] != ' '; n++) {
        /* its length */
    }
    at = add_string(at, file, n, 0);
    bootparam.argv[0] = bootparam.strings;
    for (i = 1; flags && *flags && i < 7; i++) {
        while (*flags == ' ') {
            flags++;
        }
        for (n = 0; flags[n] && flags[n] != ' '; n++) {
            /* the length of the word */
        }
        if (n) {
            at = add_string(at, flags, n, i);
        }
        flags += n;
    }
    bootparam.dev[0] = dev[0];
    bootparam.dev[1] = dev[1];
    bootparam.ctlr = ctlr;
    bootparam.unit = unit;
    bootparam.part = part;

    printf("Boot: %s", bootparam.argv[0]);
    for (i = 1; bootparam.argv[i]; i++) {
        printf(" %s", bootparam.argv[i]);
    }
    printf("\n");
    __asm__ volatile("cli");
    pic_init();
    v_interrupt_word = 0;
    go_boot(BOOT_ADDR);
}

void boot_returned(void)
{
    idt_load();
    pic_init();
    printf("\nThe boot program ended.\n");
    for (;;) {
        extern void monitor(int);

        monitor(0);
    }
}

/* "[DEV(c,u,p)][FILE] [FLAGS]", from the line at lineptr */
static void boot_line(void)
{
    const char *dev = NULL, *file = NULL;
    int num[3] = { 0, 0, 0 }, i;

    skip_blanks();
    if (lineptr[0] && lineptr[1] && lineptr[2] == '(') {
        dev = (const char *)lineptr;
        lineptr += 3;
        for (i = 0; i < 3 && *lineptr && *lineptr != ')'; i++) {
            num[i] = getnum();
            if (*lineptr == ',') {
                lineptr++;
            } else if (*lineptr != ')') {
                break;
            }
        }
        if (*lineptr != ')') {
            printf("Say b sd(0,2,0) or b fd(0,0,0), then a file and flags.\n");
            return;
        }
        lineptr++;
    }
    if (*lineptr && *lineptr != ' ' && *lineptr != '-') {
        file = (const char *)lineptr;
        while (*lineptr && *lineptr != ' ') {
            lineptr++;
        }
    }
    skip_blanks();
    boot(dev, num[0], num[1], num[2], file, (const char *)lineptr);
}

/* ---- the monitor ---- */

static void help(void)
{
    printf("b [sd(0,2,0)][vmunix] [-s] [-a]  boot (-s single user, -a ask)\n"
           "c                                continue\n"
           "k                                reset the machine\n"
           "q offset [value]                 show or set an NVRAM byte\n"
           "e address [count]                show memory\n"
           "All numbers are hexadecimal.  Boot devices: fd(0,0,0) diskette, "
           "sd(0,t,0) disk\nwith SCSI ID t.\n");
}

static void nvram_command(void)
{
    u32 off;

    skip_blanks();
    off = getnum() & 0x7ff;
    skip_blanks();
    if (hexdigit(*lineptr) >= 0) {
        R8(V_NVRAM + off) = getnum();
    }
    printf("NVRAM %03x: %02x\n", off, R8(V_NVRAM + off));
}

static void examine_command(void)
{
    u32 addr, n;

    skip_blanks();
    addr = getnum() & ~3;
    skip_blanks();
    n = hexdigit(*lineptr) >= 0 ? getnum() : 1;
    for (u32 i = 0; i < n; i++, addr += 4) {
        if (!(i & 7)) {
            printf("%s%08x:", i ? "\n" : "", addr);
        }
        printf(" %08x", R32(addr));
    }
    printf("\n");
}

void monitor(int can_continue)
{
    if (!can_continue) {
        printf("Type h for help.\n");
    }
    for (;;) {
        prompt_line(">");
        skip_blanks();
        switch (*lineptr ? *lineptr++ | 0x20 : 0) {
        case 'b':
            if (in_kernel) {
                boot_me((const char *)lineptr);
            }
            boot_line();
            break;
        case 'c':
            if (can_continue) {
                return;
            }
            printf("Nothing to continue.\n");
            break;
        case 'k':
            machine_reset();
        case 'q':
            nvram_command();
            break;
        case 'e':
            examine_command();
            break;
        case 0:
            break;
        default:
            help();
            break;
        }
    }
}

/*
 * From a running kernel or boot program.  Take the interrupts for the time in
 * the monitor, so that it can wait for a key with the processor stopped.
 */
static void enter_monitor(void)
{
    struct {
        u16 limit, base_low, base_high;
    } old;
    u8 imr[3], vect = R8(V_82380 + 0x38);
    u32 flags;

    __asm__ volatile("pushfl; popl %0; cli" : "=r"(flags));
    imr[0] = R8(V_82380 + IMR_A);
    imr[1] = R8(V_82380 + IMR_B);
    imr[2] = R8(V_82380 + IMR_C);
    R8(V_82380 + IMR_B) = R8(V_82380 + IMR_C) = 0xff;
    R8(V_82380 + IMR_A) = 0xfe;
    R8(V_82380 + 0x38) = 0x38;
    __asm__ volatile("sidt %0" : "=m"(old));
    idt_load();
    in_kernel = 1;

    monitor(1);

    __asm__ volatile("lidt %0" : : "m"(old));
    R8(V_82380 + 0x38) = vect;
    R8(V_82380 + IMR_A) = imr[0];
    R8(V_82380 + IMR_B) = imr[1];
    R8(V_82380 + IMR_C) = imr[2];
    __asm__ volatile("pushl %0; popfl" : : "r"(flags) : "cc");
}

static void exit_to_mon(void)
{
    enter_monitor();
}

static void abortent(void)
{
    printf("\nAbort\n");
    enter_monitor();
}

struct trap_frame {
    u32 edi, esi, ebp, esp, ebx, edx, ecx, eax;
    u32 number, error, eip, cs, eflags;
};

void trap(struct trap_frame *f)
{
    u32 cr2;

    __asm__ volatile("movl %%cr2, %0" : "=r"(cr2));
    printf("\nException %d, error %x at %x (CR2 %x)\n", f->number, f->error,
           f->eip, cr2);
    printf("eax %08x ebx %08x ecx %08x edx %08x\n"
           "esi %08x edi %08x ebp %08x efl %08x\n",
           f->eax, f->ebx, f->ecx, f->edx, f->esi, f->edi, f->ebp, f->eflags);
    in_kernel = 1;
    for (;;) {
        monitor(0);
    }
}

/* ---- the rest of the vector table ---- */

static void set_leds(int v)
{
    leds = v;
    R16(V_DIAGA) = v;
}

/* 25 to 40 in /boot, up to 65 in the kernel, 61 when the root is mounted */
static void progress_meter(int n)
{
    if (n >= 61) {
        idle_install();
    }
}

static void nothing(void)
{
}

static int zero(void)
{
    return 0;
}

static const char mon_id[] = VERSION;

struct romvec {
    const void *v[76];
};

#define V(offset)       .v[(offset) / 4]

__attribute__((section(".romvec"), used))
static const struct romvec romvec = {
    V(0x00) = (void *)0x33fff0,         /* the stack */
    V(0x04) = machine_reset,
    V(0x08) = &resetaddr,
    V(0x0c) = &bootparam_ptr,
    V(0x10) = &memorysize,
    V(0x14) = getchar,
    V(0x18) = putchar,
    V(0x1c) = mayget,
    V(0x20) = mayput,
    V(0x24) = &echo,
    V(0x28) = &insource,
    V(0x2c) = &outsink,
    V(0x30) = getkey,
    V(0x34) = initgetkey,
    V(0x38) = &translation,
    V(0x3c) = &keybid,
    V(0x40) = &screen_x,
    V(0x44) = &screen_y,
    V(0x48) = keybuf,
    V(0x4c) = mon_id,
    V(0x50) = fwritechar,
    V(0x54) = &fb_address,
    V(0x58) = &fontptr,
    V(0x5c) = fwritestr,
    V(0x60) = boot_me,
    V(0x64) = linebuf,
    V(0x68) = &lineptr,
    V(0x6c) = &linesize,
    V(0x70) = getline,
    V(0x74) = getone,
    V(0x78) = peekchar,
    V(0x7c) = &fb_there,
    V(0x80) = getnum,
    V(0x84) = printf,
    V(0x88) = printhex,
    V(0x8c) = &leds,
    V(0x90) = set_leds,
    V(0x94) = nothing,
    V(0x98) = abortent,
    V(0x9c) = &nmiclock,
    V(0xa0) = &fb_type,
    V(0xa4) = (void *)5,                /* the version of this table */
    V(0xa8) = keybuf,
    V(0xac) = (void *)V_KEYBOARD,
    V(0xb0) = &keyrinit,
    V(0xb4) = &keyrtick,
    V(0xb8) = &memoryavail,
    V(0xbc) = &resetaddr,
    V(0xc0) = &resetmap,
    V(0xc4) = exit_to_mon,
    V(0xc8) = &memorybitmap,
    V(0xcc) = nothing,
    V(0xd0) = &vector_cmd,
    V(0xe4) = tickhand,
    V(0xe8) = start_timer,
    V(0xec) = progress_meter,
    V(0xf0) = nothing,                  /* init_pmeter */
    V(0xf4) = &v_interrupt_word,
    V(0xf8) = NULL,
    V(0xfc) = nothing,                  /* power-on tests */
    V(0x100) = zero,
    V(0x104) = zero,
    V(0x108) = NULL,
    V(0x10c) = nothing,
    V(0x110) = mayget,
    V(0x114) = zero,
    V(0x118) = zero,
    V(0x11c) = nothing,
    V(0x120) = nothing,
    V(0x124) = nothing,
    V(0x128) = nothing,
    V(0x12c) = nothing,
};

/* ---- the start ---- */

static void banner(void)
{
    const volatile u8 *id = (const volatile u8 *)V_IDPROM;

    printf("%s, %d MB memory installed.\n", VERSION, memorysize >> 20);
    printf("Ethernet address %x:%x:%x:%x:%x:%x, Host ID: %02x%02x%02x%02x.\n\n",
           id[2], id[3], id[4], id[5], id[6], id[7], id[1], id[12], id[13],
           id[14]);
}

void prom_main(u32 memory)
{
    int again = saved->magic == SAVED_MAGIC, c;

    saved->magic = 0;
    bootparam_ptr = &bootparam;
    memorysize = memoryavail = memory;
    keyrinit = 500;
    keyrtick = 50;
    R8(V_SYSCTRL) = 0x10;
    idt_load();
    pic_init();
    start_timer();

    scc_init(V_SERIAL + 8, 14);                 /* 9600 baud */
    scc_init(V_SERIAL, 14);
    scc_init(V_KEYBOARD + 8, 126);              /* 1200 baud */
    R8(V_KEYBOARD + 12) = 1;                    /* reset the keyboard */
    screen_init();
    c = R8(V_NVRAM + EE_CONSOLE);
    if (c == 0x10 || c == 0x11 || !fb_there) {
        insource = outsink = c == 0x11 ? 2 : 1;
    }

    banner();
    if (again) {
        copy_string((char *)linebuf, (const char *)saved->boot,
                    sizeof(linebuf));
        lineptr = linebuf;
        boot_line();
    } else {
        printf("Esc stops the boot.\n");
        for (int i = 0; i < 100; i++) {
            delay(10);
            if (mayget() == 27) {
                break;
            }
            if (i < 99) {
                continue;
            }
            if (R8(V_NVRAM + EE_DEFBOOT) == 0x12) {
                volatile u8 *e = (volatile u8 *)V_NVRAM + EE_BOOTDEV;
                char dev[3] = { e[0], e[1], 0 };

                boot(dev, e[2], e[3], e[4], NULL, NULL);
            }
            boot(NULL, 0, 0, 0, NULL, NULL);
        }
    }
    for (;;) {
        monitor(0);
    }
}
