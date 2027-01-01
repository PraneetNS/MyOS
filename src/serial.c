#include "serial.h"
#include "io.h"
#include "vga.h"
#include <stdarg.h>

#include "tty.h"
#include "idt.h"
#include "errno.h"
#include "scheduler.h"
#include "signal.h"
#include "vfs.h"
#include "timer.h"

#define COM1 COM1_PORT

void serial_drain_to_tty(void) {
    uint64_t flags = irq_save();
    tty_t* tty = tty_get_global();
    while (serial_received()) {
        char c = serial_read();
        if (tty) {
            tty_input_char(tty, c);
        }
    }
    irq_restore(flags);
}

static void serial_callback(struct registers* regs) {
    (void) regs;
    serial_drain_to_tty();
}

static char s_out[16];
static uint32_t s_out_max = 1;

void serial_init(void) {
    outb(COM1 + 1, 0x00);    /* Disable all interrupts initially */
    outb(COM1 + 3, 0x80);    /* Enable DLAB (set baud rate divisor) */
    outb(COM1 + 0, 0x01);    /* Set divisor to 1 (115200 baud) */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);    /* 8 bits, no parity, one stop bit (8N1) */
    outb(COM1 + 2, 0x07);    /* Enable 16-byte FIFO, clear, 1-byte trigger for max RX headroom */
    outb(COM1 + 4, 0x0B);    /* IRQs enabled, RTS/DSR set */
    if ((inb(COM1 + 2) & 0xC0) == 0xC0) s_out_max = sizeof(s_out); /* its buffer works */
}

void serial_install_irq(void) {
    register_interrupt_handler(36, &serial_callback); /* IRQ4 = vector 36 */
    outb(COM1 + 1, 0x01);    /* Enable Received Data Available interrupt */
    outb(COM1 + 4, 0x0B);    /* IRQs enabled, OUT2 bit set */
}

int serial_received(void) {
    return inb(COM1 + 5) & 1;
}

char serial_read(void) {
    while (serial_received() == 0);
    return inb(COM1);
}

static inline int serial_is_transmit_empty(void) {
    return inb(COM1 + 5) & 0x20;
}

void serial_putc(char c) {
    if (c == '\n') {
        while (serial_is_transmit_empty() == 0);
        outb(COM1, '\r');
    }
    while (serial_is_transmit_empty() == 0);
    outb(COM1, c);
}

/*
 * For more than one character: a chip with a buffer takes 16 at a time when it says that it is empty, and in a
 * virtual machine a string of them costs no more than one. serial_out_end() sends the rest. Interrupts are off.
 */
static uint32_t s_out_n;

void serial_out_end(void) {
    if (!s_out_n) return;
    while (serial_is_transmit_empty() == 0);
    const char* from = s_out;
    uint64_t n = s_out_n;
    asm volatile ("rep outsb" : "+S"(from), "+c"(n) : "d"((uint16_t)COM1) : "memory");
    s_out_n = 0;
}

void serial_out(char c) {
    if (c == '\n') {
        s_out[s_out_n++] = '\r';
        if (s_out_n == s_out_max) serial_out_end();
    }
    s_out[s_out_n++] = c;
    if (s_out_n == s_out_max) serial_out_end();
}

void serial_puts(const char* s) {
    if (!s) return;
    while (*s) {
        serial_putc(*s++);
    }
}

static void print_number(void (*put_func)(char), uint64_t n, int base, int is_signed, int width, char pad) {
    char buf[64];
    int i = 0;
    const char digits[] = "0123456789abcdef";
    int negative = 0;

    if (is_signed && (int64_t)n < 0) {
        negative = 1;
        n = -(int64_t)n;
    }

    if (n == 0) {
        buf[i++] = '0';
    } else {
        while (n > 0) {
            buf[i++] = digits[n % base];
            n /= base;
        }
    }

    if (negative) {
        if (pad == '0') {
            put_func('-');
            negative = 0;
            if (width > 0) width--;
        } else {
            buf[i++] = '-';
        }
    }

    while (width > i) {
        put_func(pad);
        width--;
    }

    while (i > 0) {
        put_func(buf[--i]);
    }
}

/* For "%-16s": counts what a conversion prints, to fill up behind it. All callers have interrupts off. */
static void (*s_counted_put)(char);
static int s_counted;

static void put_counted(char c) {
    s_counted++;
    s_counted_put(c);
}

static void kvprintf(void (*out)(char), const char* fmt, va_list args) {
    for (size_t i = 0; fmt[i] != '\0'; i++) {
        void (*put_func)(char) = out;
        if (fmt[i] != '%') {
            put_func(fmt[i]);
            continue;
        }

        i++;
        if (fmt[i] == '\0') break;

        char pad = ' ';
        int width = 0;
        int left = fmt[i] == '-';
        if (left) i++;
        if (fmt[i] == '0') {
            pad = '0';
            i++;
        }
        while (fmt[i] >= '0' && fmt[i] <= '9') {
            width = width * 10 + (fmt[i] - '0');
            i++;
        }
        if (fmt[i] == '\0') break;
        int fill = left ? width : 0;
        if (left) {
            width = 0;
            pad = ' ';
            s_counted = 0;
            s_counted_put = out;
            put_func = put_counted;
        }

        int is_long = 0;
        if (fmt[i] == 'l') {
            is_long = 1;
            i++;
            if (fmt[i] == 'l') {
                is_long = 2;
                i++;
            }
        } else if (fmt[i] == 'z') {
            is_long = 1;
            i++;
        }
        if (fmt[i] == '\0') break;

        switch (fmt[i]) {
            case 'c': {
                char c = (char)va_arg(args, int);
                put_func(c);
                break;
            }
            case 's': {
                const char* str = va_arg(args, const char*);
                if (!str) str = "(null)";
                int len = 0;
                while (len < width && str[len]) len++;
                for (; len < width; len++) put_func(' ');
                while (*str) put_func(*str++);
                break;
            }
            case 'd':
            case 'i': {
                if (is_long) {
                    int64_t val = va_arg(args, int64_t);
                    print_number(put_func, (uint64_t)val, 10, 1, width, pad);
                } else {
                    int val = va_arg(args, int);
                    print_number(put_func, (uint64_t)(int64_t)val, 10, 1, width, pad);
                }
                break;
            }
            case 'u': {
                if (is_long) {
                    uint64_t val = va_arg(args, uint64_t);
                    print_number(put_func, val, 10, 0, width, pad);
                } else {
                    unsigned int val = va_arg(args, unsigned int);
                    print_number(put_func, (uint64_t)val, 10, 0, width, pad);
                }
                break;
            }
            case 'x': {
                if (is_long) {
                    uint64_t val = va_arg(args, uint64_t);
                    print_number(put_func, val, 16, 0, width, pad);
                } else {
                    unsigned int val = va_arg(args, unsigned int);
                    print_number(put_func, (uint64_t)val, 16, 0, width, pad);
                }
                break;
            }
            case 'p': {
                uint64_t val = (uint64_t)(uintptr_t)va_arg(args, void*);
                print_number(put_func, val, 16, 0, width ? width : 16, pad == ' ' ? '0' : pad);
                break;
            }
            case '%': {
                put_func('%');
                break;
            }
            default: {
                put_func('%');
                put_func(fmt[i]);
                break;
            }
        }
        for (; fill > s_counted; fill--) out(' ');
    }
}

/*
 * The log of the kernel. Each character on the serial port costs several exits from a virtual machine, some
 * 20 us in all, so nobody waits for them: messages go into a ring and out while the processor is idle. When
 * the kernel stops for good, or its own memory is not to be trusted, everything goes out at once.
 */
#if CONFIG_VERBOSE
#define LOG_SIZE 262144U
static char s_log[LOG_SIZE];
static uint32_t s_log_head, s_log_tail;    /* count up for ever */
static uint32_t s_log_lost;
static uint32_t s_log_drained;             /* tick of the last line that went out */
static int s_log_now;                      /* no more waiting: see above */

static void log_putc(char c) {
    if (s_log_head - s_log_tail == LOG_SIZE) {
        s_log_tail++;
        s_log_lost++;
    }
    s_log[s_log_head++ % LOG_SIZE] = c;
}

/* One line, so that the output of programs does not land inside it. Interrupts are off. */
static void log_out_line(void) {
    char c = 0;
    if (s_log_lost) {
        const uint32_t lost = s_log_lost;
        s_log_lost = 0;
        while (s_log_tail != s_log_head && s_log[s_log_tail++ % LOG_SIZE] != '\n') { } /* the rest of a line without its start */
        for (const char* t = "[log] too much at once, characters lost: "; *t; t++) serial_out(*t);
        print_number(serial_out, lost, 10, 0, 0, ' ');
        serial_out('\n');
    }
    while (s_log_tail != s_log_head && c != '\n') {
        c = s_log[s_log_tail++ % LOG_SIZE];
        serial_out(c);
    }
    serial_out_end();
    s_log_drained = timer_get_ticks();
}

int serial_log_drain(void) {
    const uint64_t f = irq_save();
    const int some = s_log_tail != s_log_head;
    if (some) log_out_line();
    irq_restore(f);
    return some;
}

/* Before a program writes to the screen: what the kernel said first is to be seen first */
void serial_log_flush(void) {
    while (serial_log_drain()) { }
}

/* If the processor is never idle, a line goes out now and then all the same */
void serial_log_tick(void) {
    if (s_log_tail != s_log_head && timer_get_ticks() - s_log_drained >= 10) log_out_line();
}

static int is_last_word(const char* fmt) {
    static const char* const words[] = { "PANIC", "KERNEL PAGE FAULT", "ASSERTION", "System halted" };
    for (unsigned w = 0; w < sizeof(words) / sizeof(words[0]); w++)
        for (const char* p = fmt; *p; p++) {
            int i = 0;
            while (words[w][i] && p[i] == words[w][i]) i++;
            if (!words[w][i]) return 1;
        }
    return 0;
}

/* Where a message goes. What was waiting goes first. */
static void (*log_way(const char* fmt, int direct))(char) {
    if (is_last_word(fmt)) s_log_now = 1;
    if (!s_log_now && !direct && scheduler_is_started()) return log_putc;
    while (s_log_tail != s_log_head) log_out_line();
    return serial_out;
}
#else
#define log_way(fmt, direct) serial_out
#endif

void (serial_printf)(const char* fmt, ...) {
    uint64_t saved_eflags = irq_save();

    va_list args;
    va_start(args, fmt);
    kvprintf(log_way(fmt, 0), fmt, args);
    serial_out_end();
    va_end(args);

    irq_restore(saved_eflags);
}

static void kprint_char(char c) {
    terminal_putchar(c);
    serial_out(c);
}

void kprintf(const char* fmt, ...) {
    uint64_t saved_eflags = irq_save();

    va_list args;
    va_start(args, fmt);
    (void)log_way(fmt, 1);
    kvprintf(kprint_char, fmt, args);
    serial_out_end();
    va_end(args);

    irq_restore(saved_eflags);
}

void kvprintf_all(const char* fmt, va_list args) {
    uint64_t flags = irq_save();
    (void)log_way(fmt, 1);
    kvprintf(kprint_char, fmt, args);
    serial_out_end();
    irq_restore(flags);
}

static char* s_ksnprintf_ptr = NULL;
static size_t s_ksnprintf_rem = 0;
static size_t s_ksnprintf_written = 0;

static void ksnprintf_putc(char c) {
    if (s_ksnprintf_rem > 1) {
        *s_ksnprintf_ptr++ = c;
        s_ksnprintf_rem--;
    }
    s_ksnprintf_written++;
}

int ksnprintf(char* buf, size_t size, const char* fmt, ...) {
    if (!buf || size == 0) return 0;
    uint64_t saved_eflags = irq_save();
    s_ksnprintf_ptr = buf;
    s_ksnprintf_rem = size;
    s_ksnprintf_written = 0;

    va_list args;
    va_start(args, fmt);
    kvprintf(ksnprintf_putc, fmt, args);
    va_end(args);

    *s_ksnprintf_ptr = '\0';
    int ret = (int)s_ksnprintf_written;
    irq_restore(saved_eflags);
    return ret;
}

/* --- COM2 (/dev/serial1) raw byte device --- */
#define COM2 COM2_PORT
#define SERIAL1_RX_BUF_SIZE CONFIG_SERIAL1_BUFFER

static uint8_t s_serial1_rx_buf[SERIAL1_RX_BUF_SIZE];
static volatile uint32_t s_serial1_rx_head = 0;
static volatile uint32_t s_serial1_rx_tail = 0;
static volatile uint32_t s_serial1_rx_count = 0;
static int s_serial1_read_wait = 0;

static inline uint64_t serial1_irq_save(void) {
    return irq_save();
}

static inline void serial1_irq_restore(uint64_t flags) {
    irq_restore(flags);
}

static void serial1_callback(struct registers* regs) {
    (void) regs;
    int received = 0;
    while (inb(COM2 + 5) & 1) {
        if (s_serial1_rx_count >= SERIAL1_RX_BUF_SIZE) {
            /* Leave the rest in the UART until serial1_read makes room. QEMU then holds the sender. */
            outb(COM2 + 1, 0x00);
            break;
        }
        s_serial1_rx_buf[s_serial1_rx_head] = (uint8_t) inb(COM2);
        s_serial1_rx_head = (s_serial1_rx_head + 1) % SERIAL1_RX_BUF_SIZE;
        s_serial1_rx_count++;
        received = 1;
    }
    if (received) {
        scheduler_wake_channel(&s_serial1_read_wait);
    }
}

void serial1_init(void) {
    outb(COM2 + 1, 0x00);    /* Disable all interrupts initially */
    outb(COM2 + 3, 0x80);    /* Enable DLAB (set baud rate divisor) */
    outb(COM2 + 0, 0x01);    /* Set divisor to 1 (115200 baud) */
    outb(COM2 + 1, 0x00);
    outb(COM2 + 3, 0x03);    /* 8 bits, no parity, one stop bit (8N1) */
    outb(COM2 + 2, 0xC7);    /* Enable FIFO, clear them, 14-byte threshold */
    outb(COM2 + 4, 0x0B);    /* IRQs enabled, RTS/DSR set */

    s_serial1_rx_head = 0;
    s_serial1_rx_tail = 0;
    s_serial1_rx_count = 0;
}

void serial1_install_irq(void) {
    register_interrupt_handler(35, &serial1_callback); /* IRQ3 = vector 35 */
    outb(COM2 + 1, 0x01);    /* Enable Received Data Available interrupt */
    outb(COM2 + 4, 0x0B);    /* IRQs enabled, OUT2 bit set */
}

int serial1_read(uint8_t* buf, uint32_t count, int nonblock) {
    if (count == 0) return 0;

    while (1) {
        uint32_t f = serial1_irq_save();
        if (s_serial1_rx_count > 0) {
            uint32_t n = 0;
            while (n < count && s_serial1_rx_count > 0) {
                buf[n++] = s_serial1_rx_buf[s_serial1_rx_tail];
                s_serial1_rx_tail = (s_serial1_rx_tail + 1) % SERIAL1_RX_BUF_SIZE;
                s_serial1_rx_count--;
            }
            outb(COM2 + 1, 0x01); /* serial1_callback may have turned the interrupt off */
            serial1_irq_restore(f);
            return (int) n;
        }
        serial1_irq_restore(f);

        if (nonblock) return -EAGAIN;
        if (signal_has_deliverable(scheduler_current())) return -EINTR;
        scheduler_wait_channel(&s_serial1_read_wait);
        if (signal_has_deliverable(scheduler_current())) return -EINTR;
    }
}

int serial1_write(const uint8_t* buf, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        while ((inb(COM2 + 5) & 0x20) == 0);
        outb(COM2, buf[i]);
    }
    return (int) count;
}

short serial1_poll(short events, void** chan_out) {
    short revents = 0;
    if (events & POLLOUT) revents |= POLLOUT;
    if (events & POLLIN) {
        uint32_t f = serial1_irq_save();
        if (s_serial1_rx_count > 0) {
            revents |= POLLIN;
        } else if (chan_out && !*chan_out) {
            *chan_out = &s_serial1_read_wait;
        }
        serial1_irq_restore(f);
    }
    return revents;
}
