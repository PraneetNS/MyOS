#ifndef TRACE_H
#define TRACE_H

/*
 * Trace points, the sampling profiler and system call statistics (docs/performance.md).
 *
 * A trace point is a no-op of five bytes in the code. Switching tracing on turns all of them into
 * jumps to the code that records, switching it off turns them back. Nothing is tested while it is off.
 */

#include <stdint.h>
#include "config.h"

struct registers;
struct process;
struct vnode;

/* KEY_SYSCALL is on when one of the others is: one test in the system call path and not two */
enum { KEY_TRACE = 0, KEY_STATS = 1, KEY_SYSCALL = 2 };

/* What to record, for the mask of "start" */
#define TR_SYSCALL  0x01U
#define TR_SCHED    0x02U
#define TR_FAULT    0x04U
#define TR_IRQ      0x08U
#define TR_LOCK     0x10U
#define TR_BLOCK    0x20U
#define TR_NET      0x40U
#define TR_ALL      0x7FU

enum trace_event {
    EV_NAME,            /* a, b: the first 16 characters of the name of this process */
    EV_SYSCALL, EV_SYSRET,      /* number, first argument; number, result */
    EV_SWITCH,          /* a: the thread that runs from now on */
    EV_IDLE,            /* 1: the processor stops, 0: it goes on */
    EV_WAKE,            /* a: thread */
    EV_FAULT, EV_FAULT_END,     /* address, error code */
    EV_IRQ, EV_IRQ_END,         /* number */
    EV_LOCK_WAIT, EV_LOCK_GOT,  /* mutex; the first 8 characters of its name */
    EV_BLOCK, EV_BLOCK_END,     /* sector, count | write << 32 | flush << 33; sector, result */
    EV_NET_TX, EV_NET_TX_DONE, EV_NET_RX,   /* length */
    EV_COUNT
};

#if CONFIG_TRACE

extern uint32_t g_trace_mask;
void trace_add(enum trace_event type, uint64_t a, uint64_t b);
void trace_switch(struct process* next);
uint64_t trace_text(const char* s); /* its first 8 characters as a number */
void trace_syscall_done(uint32_t nr, uint64_t cycles);
void trace_nmi(struct registers* regs);
void trace_timer(struct registers* regs);   /* one sample, when there is no hardware counter */
/* For /proc: trace, profile, syscalls */
int trace_proc_lookup(const char* name, struct vnode** out);
const char* trace_proc_name(int index);

static inline __attribute__((always_inline)) int static_key(const int key) {
    asm goto ("1: .byte 0x0f, 0x1f, 0x44, 0x00, 0x00\n\t"
              ".pushsection .trace_sites, \"a\"\n\t"
              ".balign 8\n\t"
              ".quad 1b, %l[on], %c0\n\t"
              ".popsection"
              : : "i" (key) : : on);
    return 0;
on: __attribute__((cold));
    return 1;
}

#define TRACE(what, type, a, b) do { \
    if (static_key(KEY_TRACE) && (g_trace_mask & (what))) trace_add((type), (uint64_t)(a), (uint64_t)(b)); } while (0)
#define TRACE_SWITCH(next) do { if (static_key(KEY_TRACE) && (g_trace_mask & TR_SCHED)) trace_switch(next); } while (0)

#else

static inline int static_key(int key) { (void)key; return 0; }
#define TRACE(what, type, a, b) do { } while (0)
#define TRACE_SWITCH(next) do { } while (0)

#endif
#endif
