#ifndef CLOCK_H
#define CLOCK_H

#include <stdint.h>
#include "config.h"

struct process;
struct address_space;

#define NS_PER_SEC  1000000000ULL
#define NS_PER_TICK 10000000ULL
#define CLOCK_NEVER (UINT64_MAX / 2)

/* Time since the start in ns: exact with a usable time stamp counter, else in steps of a tick */
uint64_t clock_ns(void);
uint64_t clock_real_sec(void);   /* time of day at the start, in seconds */
int clock_is_exact(void);

/* ns from now, or CLOCK_NEVER if that is too far away */
uint64_t clock_deadline(uint64_t sec, uint64_t nsec);

void clock_init(void);           /* before interrupts are on */
void clock_init_interrupt(void); /* when registers of devices can be mapped */
void clock_tick(uint32_t ticks); /* each tick of the timer */

/* An interrupt at this time, if the machine has a timer for it. The ticks come in any case. */
void clock_interrupt_at(uint64_t ns);
void clock_interrupt_done(void);

#define CLOCK_VECTOR 64

#if CONFIG_VDSO
/* Frame behind a page of the mapping that programs get: 0 the clock, 1 the code */
uint64_t vdso_frame(uint64_t page);
#define VDSO_SIZE 8192
#endif

#endif
