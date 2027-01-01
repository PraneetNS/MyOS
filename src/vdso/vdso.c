/*
 * The part of the kernel that programs call without a system call: a small shared library in every address space
 * (AT_SYSINFO_EHDR), right behind the page with the clock. The C libraries of Linux programs look for these names.
 */
#include "clock_page.h"

extern const volatile struct clock_page clock_page __attribute__((visibility("hidden")));

struct spec { int64_t sec, nsec; };
struct val { int64_t sec, usec; };
struct zone { int32_t minutes_west, dst; };

#define EXPORT __attribute__((visibility("default")))

static inline long ask(long nr, long a, long b) {
    long ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return ret;
}

static inline int read_clock(int clock, struct spec* t) {
    uint64_t ns, real;
    /* 0 time of day, 1 monotonic, 4 raw, 5 and 6 coarse, 7 since the start */
    if ((unsigned)clock > 7 || !((1U << clock) & 0xF3) || !clock_page_read(&clock_page, &ns, &real))
        return (int)ask(228, clock, (long)t);
    t->sec = (int64_t)(ns / 1000000000U + (clock == 0 || clock == 5 ? real : 0));
    t->nsec = (int64_t)(ns % 1000000000U);
    return 0;
}

EXPORT int __vdso_clock_gettime(int clock, struct spec* t) { return read_clock(clock, t); }

EXPORT int __vdso_gettimeofday(struct val* t, struct zone* z) {
    struct spec now;
    read_clock(0, &now);
    if (t) {
        t->sec = now.sec;
        t->usec = now.nsec / 1000;
    }
    if (z) z->minutes_west = z->dst = 0;
    return 0;
}

EXPORT int64_t __vdso_time(int64_t* t) {
    struct spec now;
    read_clock(0, &now);
    if (t) *t = now.sec;
    return now.sec;
}
