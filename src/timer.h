#ifndef TIMER_H
#define TIMER_H

#include <stdint.h>

struct process;

void timer_install(uint32_t frequency);
void timer_set_speed(uint32_t factor); /* interrupts for each tick, for the profiler */
uint32_t timer_get_ticks(void);
uint32_t timer_get_idle_ticks(void);

void timer_sleep_enqueue(struct process* p, uint32_t deadline);
/* The same for a time of clock_ns(). Both queues let go of the process with timer_sleep_dequeue(). */
void timer_sleep_until(struct process* p, uint64_t ns);
void timer_sleep_dequeue(struct process* p);
int timer_sleep_queue_count(void);

/* The current process sleeps until this time of clock_ns(). Returns 0, or -EINTR for a signal. */
int timer_sleep(uint64_t until);

#endif
