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

EXPORT int __vdso_clock_gettime(int clock, struct spec* t) {
    uint64_t ns, real;
    /* 0 time of day, 1 monotonic, 4 raw, 5 and 6 coarse, 7 since the start */
    if ((unsigned)clock > 7 || !((1U << clock) & 0xF3) || !clock_page_read(&clock_page, &ns, &real))
        return (int)ask(228, clock, (long)t);
    t->sec = (int64_t)(ns / 1000000000U + (clock == 0 || clock == 5 ? real : 0));
    t->nsec = (int64_t)(ns % 1000000000U);
    return 0;
}

EXPORT int __vdso_gettimeofday(struct val* t, struct zone* z) {
    uint64_t ns, real;
    if (!clock_page_read(&clock_page, &ns, &real)) return (int)ask(96, (long)t, (long)z);
    if (t) {
        t->sec = (int64_t)(ns / 1000000000U + real);
        t->usec = (int64_t)(ns % 1000000000U / 1000U);
    }
    if (z) z->minutes_west = z->dst = 0;
    return 0;
}

EXPORT int64_t __vdso_time(int64_t* t) {
    uint64_t ns, real;
    int64_t now;
    if (clock_page_read(&clock_page, &ns, &real)) now = (int64_t)(ns / 1000000000U + real);
    else {
        struct val v;
        ask(96, (long)&v, 0);
        now = v.sec;
    }
    if (t) *t = now;
    return now;
}
