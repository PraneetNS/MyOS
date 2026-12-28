#ifndef DRIVERS_POLL_H
#define DRIVERS_POLL_H

/*
 * Waiting for a device without interrupts. A wait spins for a short time, since most
 * requests finish quickly, and then gives the CPU to other processes between looks.
 *
 *   poll_t w;
 *   int rc = -EIO;
 *   poll_begin(&w, 500);
 *   do {
 *       if (device is ready) { rc = 0; break; }
 *   } while (!poll_expired(&w));
 *   poll_end(&w);
 *
 * The condition is always looked at once more after the deadline: the CPU may have been
 * away for longer than the timeout although the device was fast.
 */

#include <stdint.h>
#include "io.h"
#include "timer.h"
#include "scheduler.h"

/*
 * About 0.5 to 1 ms. Next to a busy process, giving up the CPU costs a whole time slice, so
 * this has to be longer than a normal request of 128 KB.
 */
#define POLL_SPIN_CYCLES 2000000ULL

typedef struct {
    uint64_t flags;
    uint64_t cycles;
    uint32_t start;
    uint32_t ticks;
    int late;
} poll_t;

static inline void poll_begin(poll_t* w, uint32_t ms) {
    w->flags = irq_save();
    asm volatile ("sti"); /* the deadline needs the timer */
    w->cycles = rdtsc_cycles();
    w->start = timer_get_ticks();
    w->ticks = ms / 10 + 1;
    w->late = 0;
}

static inline int poll_expired(poll_t* w) {
    if (w->late) return 1;
    if (timer_get_ticks() - w->start > w->ticks) w->late = 1;
    else if (rdtsc_cycles() - w->cycles > POLL_SPIN_CYCLES) scheduler_yield(); /* does nothing before the scheduler runs */
    /* Every look at a device register is expensive, above all in a virtual machine */
    for (int i = 0; i < 32; i++) asm volatile ("pause");
    return 0;
}

static inline void poll_end(poll_t* w) {
    irq_restore(w->flags);
}

static inline void poll_sleep(uint32_t ms) {
    poll_t w;
    poll_begin(&w, ms);
    while (!poll_expired(&w)) { }
    poll_end(&w);
}

#endif
