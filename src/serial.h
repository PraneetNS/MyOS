#ifndef SERIAL_H
#define SERIAL_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

#define COM1_PORT 0x3F8
#define COM2_PORT 0x2F8

void serial_init(void);
void serial_putc(char c);
void serial_out(char c);        /* the same for many, then serial_out_end(), all with interrupts off */
void serial_out_end(void);
void serial_puts(const char* s);
void serial_printf(const char* fmt, ...);
#if CONFIG_VERBOSE
int serial_log_drain(void);     /* send one line of what is waiting; 0: nothing was */
void serial_log_tick(void);     /* from the timer */
void serial_log_flush(void);    /* everything that is waiting */
#else
static inline int serial_log_drain(void) { return 0; }
static inline void serial_log_tick(void) { }
static inline void serial_log_flush(void) { }
/* Diagnostics are left out together with their texts, but still compiled */
#define serial_printf(...) do { if (0) (serial_printf)(__VA_ARGS__); } while (0)
#endif
void kprintf(const char* fmt, ...); /* serial port and screen, in every build */
void kvprintf_all(const char* fmt, __builtin_va_list args); /* kprintf for functions with "..." */
int ksnprintf(char* buf, size_t size, const char* fmt, ...);

int serial_received(void);
char serial_read(void);
void serial_drain_to_tty(void);
void serial_install_irq(void);

/* COM2 (/dev/serial1) raw byte device */
void serial1_init(void);
void serial1_install_irq(void);
int serial1_read(uint8_t* buf, uint32_t count, int nonblock);
int serial1_write(const uint8_t* buf, uint32_t count);
short serial1_poll(short events, void** chan_out);

#endif
