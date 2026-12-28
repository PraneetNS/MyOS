/* Stands in for src/io.h: a normal program may not turn interrupts off */
#ifndef IO_H
#define IO_H
#include <stdint.h>
static inline uint64_t irq_save(void) { return 0; }
static inline void irq_restore(uint64_t f) { (void)f; }
#endif
