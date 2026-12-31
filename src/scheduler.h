#ifndef SCHEDULER_H
#define SCHEDULER_H

#include "process.h"

/* Starts the scheduler by switching into process 0 (the shell). Call
   once, after process_init_table(). Never returns. */
void scheduler_start(void);

/* Called from the timer IRQ; no-op until scheduler_start() has run. */
void scheduler_tick(void);
void scheduler_request_preempt(void);
void scheduler_reap_zombie_threads(void);
void scheduler_zombie_thread(void); /* a thread has become PROC_ZOMBIE */

/* Called from a process's sys_exit (or a fatal page fault): tears the
   current process down via process_destroy() and switches to whatever
   process is next in the round-robin rotation (always at least the
   shell, which never exits). Never returns. */
void scheduler_exit_current(int exit_status);

/* The process currently executing -- used by process.c's trampoline to
   find its own entry point/stack on a brand-new process's first run. */
process_t* scheduler_current(void);

/* Called from sys_spawn_wait's syscall handler after spawning a child:
   marks the calling process WAITING (so the scheduler won't pick it
   again) and switches away immediately. Returns once
   scheduler_exit_current() wakes it back up when child_pid exits -- at
   that point this looks, to the caller, just like an ordinary function
   return. */
void scheduler_wait_for(int child_pid);
void scheduler_sleep_waitpid_irq(int child_pid, uint64_t saved_flags);
void wake_waiters_for(int pid);

/* Stage 14: generic channel sleep/wakeup mechanism for blocked pipes/events */
void scheduler_wait_channel(void* channel);
void scheduler_sleep_channel_irq(void* channel, uint64_t saved_flags);
void scheduler_wake_channel(void* channel);
uint64_t scheduler_wake_epoch(void);
void scheduler_wait_poll(void);
void scheduler_sleep_poll_irq(uint64_t saved_flags);
void scheduler_wait_until(volatile int* flag, void* channel);
int  scheduler_is_started(void);

/* Yield CPU voluntarily to the next ready task */
void scheduler_yield(void);

/* Wait for ready state or idle (used by blocking primitives) */
void scheduler_wait_or_idle(process_t* me);
void scheduler_wait_or_idle_for_owner(process_t* me, int owner_id);

#endif
