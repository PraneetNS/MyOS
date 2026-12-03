#ifndef STRESS_H
#define STRESS_H

#include <stdint.h>
#include <stddef.h>

#ifdef MYOS_STRESS

void     stress_init(uint64_t seed);
void     stress_load_seed_file(void);
void     stress_set_seed(uint64_t seed);
uint64_t stress_get_seed(void);
uint64_t stress_next_u64(void);

/* (a) Preemption injection at IRQ-enabled kernel points */
void     stress_maybe_preempt(const char* site, uint32_t denom);
int      stress_random_timeslice(void);

/* (b) might_sleep() & lockdep-lite */
void     stress_might_sleep(const char* site);
void     stress_lockdep_acquire(const char* lock_name);
void     stress_lockdep_release(const char* lock_name);
void     stress_lockdep_clear_current(void);

/* (c) Wait/wake protocol check: slept when condition was already true */
void     stress_record_slept_cond_true(const char* site);

int      stress_format_stats(char* buf, size_t cap);

#define STRESS_PREEMPT(site, denom)       stress_maybe_preempt((site), (denom))
#define MIGHT_SLEEP(site)                 stress_might_sleep((site))
#define STRESS_LOCKDEP_ACQ(name)          stress_lockdep_acquire((name))
#define STRESS_LOCKDEP_REL(name)          stress_lockdep_release((name))
#define STRESS_LOCKDEP_CLEAR()            stress_lockdep_clear_current()
#define STRESS_CHECK_SLEEP_COND(cond, site) do { \
    if (cond) stress_record_slept_cond_true((site)); \
} while (0)

#else

static inline void stress_init(uint64_t seed) { (void)seed; }
static inline void stress_load_seed_file(void) {}
static inline void stress_set_seed(uint64_t seed) { (void)seed; }
static inline uint64_t stress_get_seed(void) { return 0; }
static inline int stress_format_stats(char* buf, size_t cap) {
    if (!buf || cap < 2) return 0;
    const char* s = "MYOS_STRESS=0 (disabled)\n";
    size_t i = 0;
    while (s[i] && i + 1 < cap) { buf[i] = s[i]; i++; }
    buf[i] = '\0';
    return (int)i;
}

#define STRESS_PREEMPT(site, denom)         ((void)0)
#define MIGHT_SLEEP(site)                   ((void)0)
#define STRESS_LOCKDEP_ACQ(name)            ((void)0)
#define STRESS_LOCKDEP_REL(name)            ((void)0)
#define STRESS_LOCKDEP_CLEAR()              ((void)0)
#define STRESS_CHECK_SLEEP_COND(cond, site) ((void)0)

#endif /* MYOS_STRESS */

#endif /* STRESS_H */
