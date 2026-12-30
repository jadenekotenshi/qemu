/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NWS-4000 monitor
 */

#ifndef MONITOR_H
#define MONITOR_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define REG(addr)       (*(volatile uint32_t *)(0xa0000000 | (addr)))
#define PHYS(p)         ((uint32_t)(p) - 0xfff00000 + ram_size - 0x100000)

#define DIP_CONSOLE_BM  0x01
#define DIP_AUTOBOOT    0x10

#define MAP_PAGE        8192
#define BOUNCE_SIZE     65536

/* start.S */
int start_program(int howto, const char *device, int argc, char **argv,
                  void *sysinfo, uint32_t entry);
void restart(int code) __attribute__((noreturn));
int probe(uint32_t addr, int size);

/* monitor.c */
extern uint32_t ram_size;
void put_char(int c);
int get_char(void);
int char_waits(void);
void print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vprint(const char *fmt, va_list ap);
int format(char *out, const char *fmt, va_list ap);
void delay_us(uint32_t us);

size_t str_len(const char *s);
int str_cmp(const char *a, const char *b);
int str_ncmp(const char *a, const char *b, size_t n);
uint32_t number(const char *s, const char **end, int base);
void *memcpy(void *to, const void *from, size_t n);
void *memmove(void *to, const void *from, size_t n);
void *memset(void *p, int c, size_t n);

/* screen.c */
void screen_init(void);
void screen_put(int c);
void screen_size(uint32_t *rows, uint32_t *columns);
void screen_geometry(uint32_t *to);
void screen_scroll(uint32_t top, uint32_t bottom, int up);
void keyboard_init(void);
int keyboard_read(void);

/* disk.c */
#define ENXIO_          6
#define EIO_            5
#define EBADF_          9

void disk_init(void);
void disk_list(void);
int disk_open(const char *name);
int disk_close(int fd);
int disk_read(int fd, void *to, int n);
int disk_seek(int fd, int offset, int whence);

/* tables.c */
extern uint8_t dma_map[], bounce[];
void *tables_make(uint32_t apcall, char **environment, int screen);

#endif
