#ifndef KMUTEX_H
#define KMUTEX_H

#include <stdint.h>
#include <stddef.h>
#include "process.h"

#define KMUTEX_MAX_WAITERS CONFIG_MUTEX_WAITERS
#define KMUTEX_DEFAULT_WARN_MS 500U

typedef struct kmutex {
    int locked;
    int depth;
    int owner_pid;
    int wait_head;
    int wait_tail;
    int wait_count;
    process_t* waiters[KMUTEX_MAX_WAITERS];
    const char* name;

    /* Bounded hold-time instrumentation */
    uint32_t lock_tick;
    uint32_t max_held_ms;
    uint32_t warn_threshold_ms;
    uint32_t acquisitions;
    uint32_t contentions;
    uint32_t long_hold_warnings;
    int      allow_long_hold;
    void*    last_lock_ra;
} kmutex_t;

void kmutex_init(kmutex_t* m, const char* name);
void kmutex_destroy(kmutex_t* m);
void kmutex_lock(kmutex_t* m);
int kmutex_trylock(kmutex_t* m);
void kmutex_unlock(kmutex_t* m);
int kmutex_is_locked(const kmutex_t* m);
int kmutex_owner(const kmutex_t* m);

/* Mark known intentionally-long operations (e.g. multi-MB bcache_sync flush) */
void kmutex_begin_long_op(kmutex_t* m);
void kmutex_end_long_op(kmutex_t* m);

/* Debug / sanity assertions: panic if current or target process holds any mutex */
void kmutex_assert_none_held(void);
void kmutex_assert_none_held_by(process_t* p);
int  kmutex_any_held_by_current(void);

/* Format mutex statistics for /proc/kmutex */
int kmutex_format_stats(char* buf, size_t cap);

#endif
