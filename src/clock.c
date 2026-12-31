/*
 * The clock: the time stamp counter, measured against the timer chip, and the timer of the local APIC for
 * interrupts between two ticks.
 */
#include "clock.h"
#include "io.h"
#include "idt.h"
#include "ioremap.h"
#include "process.h"
#include "paging.h"
#include "rtc.h"
#include "timer.h"
#include "serial.h"
#include "vdso/clock_page.h"

#if CONFIG_EXACT_CLOCK

static union { struct clock_page page; uint8_t bytes[4096]; } s_clock __attribute__((aligned(4096)));
static uint64_t s_first_tsc;
static uint32_t s_first_tick;
static uint32_t s_next_check;

static volatile uint32_t* s_apic;
static uint64_t s_apic_mult;    /* counts of its timer = ns * this / 2^32 */

#define APIC_EOI     (0x0B0 / 4)
#define APIC_SVR     (0x0F0 / 4)
#define APIC_TIMER   (0x320 / 4)
#define APIC_LINT0   (0x350 / 4)
#define APIC_START   (0x380 / 4)
#define APIC_NOW     (0x390 / 4)
#define APIC_DIVIDE  (0x3E0 / 4)

#define PIT_HZ       1193182ULL
#define PIT_DIVISOR  11931ULL                                       /* what timer_install() sets */
#define EXACT_TICK   (PIT_DIVISOR * NS_PER_SEC / PIT_HZ)            /* 9999313 ns */

static void cpuid(uint32_t leaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    asm volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

/* A counter that runs evenly whatever the processor does. Under a hypervisor that is the case on all current machines. */
static int counter_is_steady(void) {
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    if (!(d & (1U << 4))) return 0;
    if (c & (1U << 31)) return 1;
    cpuid(0x80000000U, &a, &b, &c, &d);
    if (a < 0x80000007U) return 0;
    cpuid(0x80000007U, &a, &b, &c, &d);
    return (d >> 8) & 1;
}

/* Cycles in 1/100 s, from the second channel of the timer chip, which runs for 1/200 s */
static uint64_t measure_counter(void) {
    const uint32_t count = PIT_HZ / 200;
    outb(0x61, (uint8_t)(inb(0x61) & ~3));  /* stop, loudspeaker off */
    outb(0x43, 0xB0);                       /* channel 2, count down once */
    outb(0x42, (uint8_t)count);
    outb(0x42, (uint8_t)(count >> 8));
    outb(0x61, (uint8_t)(inb(0x61) | 1));
    const uint64_t start = clock_tsc();
    while (!(inb(0x61) & 0x20)) {
        if (clock_tsc() - start > 1000000000ULL) return 0;
    }
    const uint64_t cycles = clock_tsc() - start;
    outb(0x61, (uint8_t)(inb(0x61) & ~1));
    return cycles * PIT_HZ / (count * 100ULL);
}

void clock_init_interrupt(void) {
    uint32_t a, b, c, d;
    if (!s_clock.page.mult) return;
    cpuid(1, &a, &b, &c, &d);
    if (!(d & (1U << 9))) return;
    const uint64_t base = rdmsr64(0x1B);
    if ((base & 0xC00) != 0x800) return; /* off, or without registers in memory */
    volatile uint32_t* apic = ioremap(base & 0xFFFFFFF000ULL, 4096, IOMAP_NOCACHE);
    if (!apic) return;
    if (!(apic[APIC_SVR] & 0x100)) {
        apic[APIC_LINT0] = 0x700; /* the old interrupt controller stays in charge of the devices */
        apic[APIC_SVR] = 0x1FF;
    }
    apic[APIC_DIVIDE] = 0xB; /* by 1 */
    apic[APIC_TIMER] = 0x10000 | CLOCK_VECTOR;
    const uint64_t flags = irq_save();
    apic[APIC_START] = UINT32_MAX;
    const uint64_t start = clock_tsc(), wait = (300000ULL << 32) / s_clock.page.mult; /* 0.3 ms */
    uint64_t end;
    do end = clock_tsc(); while (end - start < wait);
    const uint32_t counted = UINT32_MAX - apic[APIC_NOW];
    apic[APIC_START] = 0;
    irq_restore(flags);
    s_apic_mult = ((uint64_t)counted << 32) / clock_scale(end - start, s_clock.page.mult);
    if (!s_apic_mult) return;
    apic[APIC_TIMER] = CLOCK_VECTOR; /* once */
    s_apic = apic;
    serial_printf("[clock] timer of the local APIC: %lu kHz\n", (unsigned long)((s_apic_mult * 1000000U) >> 32));
}

static void set_page(uint64_t tsc0, uint64_t ns0, uint64_t mult) {
    volatile struct clock_page* p = &s_clock.page;
    p->seq++;
    asm volatile ("" : : : "memory");
    p->tsc0 = tsc0;
    p->ns0 = ns0;
    p->mult = mult;
    p->real_sec = rtc_get_boot_epoch();
    p->usable = 1;
    asm volatile ("" : : : "memory");
    p->seq++;
}

void clock_init(void) {
    if (!counter_is_steady()) return;
    const uint64_t cycles = measure_counter();
    if (cycles < 100000) return; /* below 10 MHz: something is wrong */
    s_clock.page.mult = (NS_PER_TICK << 32) / cycles;
    serial_printf("[clock] time stamp counter: %lu kHz\n", (unsigned long)(cycles / 10));
}

/*
 * The time begins with the first tick. The longer it runs, the better the ticks tell how fast the counter is:
 * corrected after 10 s, 100 s and so on, without a jump. A difference of more than 0.2 % means that ticks were
 * lost, for instance because the machine was suspended.
 */
void clock_tick(uint32_t ticks) {
    const uint64_t mult = s_clock.page.mult;
    if (!mult) return;
    const uint64_t now = clock_tsc();
    if (!s_first_tsc) {
        s_first_tsc = now;
        s_first_tick = ticks;
        s_next_check = 1000;
        set_page(now, ticks * NS_PER_TICK, mult);
        return;
    }
    if (ticks - s_first_tick < s_next_check) return;
    const uint64_t better = (((ticks - s_first_tick) * EXACT_TICK) << 24) / ((now - s_first_tsc) >> 8);
    if (better > mult - mult / 500 && better < mult + mult / 500) set_page(now, clock_ns(), better);
    if (s_next_check < 100000) s_next_check *= 10;
    else {
        s_first_tsc = now;
        s_first_tick = ticks;
    }
}

uint64_t clock_ns(void) {
    uint64_t ns, real;
    if (clock_page_read(&s_clock.page, &ns, &real)) return ns;
    return timer_get_ticks() * NS_PER_TICK;
}

int clock_is_exact(void) { return s_clock.page.usable; }

void clock_interrupt_at(uint64_t ns) {
    if (!s_apic || !s_clock.page.usable) return;
    const uint64_t now = clock_ns();
    uint64_t wait = ns > now ? ns - now : 0;
    if (wait > 2 * NS_PER_TICK) wait = 2 * NS_PER_TICK; /* the ticks will ask again */
    uint32_t count = (uint32_t)clock_scale(wait, s_apic_mult) + 1;
    s_apic[APIC_START] = count;
}

void clock_interrupt_done(void) {
    if (s_apic) s_apic[APIC_EOI] = 0;
}

#if CONFIG_VDSO
extern const uint8_t vdso_image[];
uint64_t vdso_frame(uint64_t page) {
    return KERN_V2P(page == 0 ? (const void*)&s_clock : (const void*)vdso_image);
}
#endif

#else

uint64_t clock_ns(void) { return timer_get_ticks() * NS_PER_TICK; }
int clock_is_exact(void) { return 0; }
void clock_init(void) { }
void clock_init_interrupt(void) { }
void clock_tick(uint32_t ticks) { (void)ticks; }
void clock_interrupt_at(uint64_t ns) { (void)ns; }
void clock_interrupt_done(void) { }

#endif

uint64_t clock_real_sec(void) { return rtc_get_boot_epoch(); }

uint64_t clock_deadline(uint64_t sec, uint64_t nsec) {
    if (sec > CLOCK_NEVER / NS_PER_SEC - 2) return CLOCK_NEVER;
    const uint64_t end = clock_ns() + sec * NS_PER_SEC + nsec;
    return end < CLOCK_NEVER ? end : CLOCK_NEVER;
}
