#ifndef CLOCK_PAGE_H
#define CLOCK_PAGE_H

#include <stdint.h>

/*
 * The page with which programs work out the time themselves. The kernel writes it, everybody can read it.
 * Time since the start in ns = ns0 + (time stamp counter - tsc0) * mult / 2^32.
 */
struct clock_page {
    uint32_t seq;       /* odd while the kernel changes it */
    uint32_t usable;    /* 0: ask the kernel */
    uint64_t tsc0;
    uint64_t ns0;
    uint64_t mult;
    uint64_t real_sec;  /* time of day when the counting began */
};

static inline uint64_t clock_tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t clock_scale(uint64_t cycles, uint64_t mult) {
    return (uint64_t)(((unsigned __int128)cycles * mult) >> 32);
}

/* Returns 0 if the kernel has to be asked */
static inline int clock_page_read(const volatile struct clock_page* p, uint64_t* ns, uint64_t* real_sec) {
    for (;;) {
        const uint32_t seq = p->seq;
        __asm__ volatile ("" : : : "memory");
        if (!p->usable) return 0;
        if (seq & 1) continue;
        const uint64_t tsc = clock_tsc(), tsc0 = p->tsc0;
        *ns = p->ns0 + (tsc > tsc0 ? clock_scale(tsc - tsc0, p->mult) : 0);
        *real_sec = p->real_sec;
        __asm__ volatile ("" : : : "memory");
        if (p->seq == seq) return 1;
    }
}

#endif
