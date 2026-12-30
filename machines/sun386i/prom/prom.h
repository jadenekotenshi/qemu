/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM: addresses and the parts' calls to each other.
 */
#ifndef SUN386I_PROM_H
#define SUN386I_PROM_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define NULL            ((void *)0)
#define ARRAY_SIZE(a)   (sizeof(a) / sizeof((a)[0]))

#define R8(a)           (*(volatile u8 *)(a))
#define R16(a)          (*(volatile u16 *)(a))
#define R32(a)          (*(volatile u32 *)(a))

/* where the PROM maps the devices: Sun's sun386/cpu.h */
#define V_DMAMEM        0xffcc0000
#define V_MONO          0xffd00000
#define V_COLOR         0xffe00000
#define V_IDPROM        0xfff00000
#define V_NVRAM         0xfff01000
#define V_SERIAL        0xfff02000
#define V_SCSI          0xfff03000
#define V_DIAGB         0xfff04000
#define V_DIAGA         0xfff05000
#define V_SYSCTRL       0xfff06000
#define V_82380         0xfff18000
#define V_FBREGS        0xfff19000
#define V_KEYBOARD      0xfff19020
#define V_SAVED         0xfffd0180      /* outlives a reset */

#define DMA_PHYS        0x340000        /* V_DMAMEM */
#define BOOT_ADDR       0x57000         /* physical and virtual */
#define BOOT_SECTORS    15

/* NVRAM: Sun's mon/eeprom.h */
#define EE_DEFBOOT      0x18            /* 0x12: boot from the next ones */
#define EE_BOOTDEV      0x19
#define EE_CONSOLE      0x1f

static inline u8 inb(u16 port)
{
    u8 v;

    __asm__ volatile("inb %w1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(u16 port, u8 v)
{
    __asm__ volatile("outb %0, %w1" : : "a"(v), "Nd"(port));
}

struct bootparam {
    char *argv[8];
    char strings[100];
    char dev[2];
    int ctlr, unit, part;
    char *name;
    void *boottab;
};

/* prom.c */
extern int nmiclock, v_interrupt_word;
extern struct bootparam bootparam;
extern u8 insource, outsink;
void delay(int ms);
void pic_init(void);
void putchar(int c);
int mayget(void);
int printf(const char *fmt, ...);
int strlen(const char *s);
void *memcpy(void *d, const void *s, unsigned n);
void *memset(void *d, int c, unsigned n);

/* screen.c */
extern int fb_address, fb_type, fb_there, screen_x, screen_y;
void screen_init(void);
void fwritestr(const char *s, int len, int addr);

/* keyboard.c */
extern u8 keybid;
void initgetkey(void);
int getkey(void);

/* disk.c */
void dma_read(int ch, u32 phys, int len);
int scsi_boot_read(int target, int lun, u32 phys, int len);
int floppy_boot_read(int unit, u32 phys, int len);

/* idle.c */
void idle_install(void);

/* start.S */
extern void (*const trap_table[17])(void);
void isr_none(void), isr_clock(void), isr_floppy(void), idle_hook(void);
void go_boot(u32 entry) __attribute__((noreturn));

#endif
