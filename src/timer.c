#include "timer.h"
#include "idt.h"
#include "io.h"
#include "scheduler.h"
#include "process.h"
#include "signal.h"
#include "agent.h"
#include "epoll.h"
#include "console.h"
#include "serial.h"
#include "trace.h"

static volatile uint32_t tick_count = 0;
static volatile uint32_t idle_tick_count = 0;
static process_t* sleep_queue_head = 0;

static void timer_sleep_dequeue_unlocked(process_t* p) {
    if (!p || !sleep_queue_head) return;

    if (sleep_queue_head == p) {
        sleep_queue_head = p->sleep_next;
        p->sleep_next = 0;
        p->sleep_deadline = 0;
        return;
    }

    process_t* cur = sleep_queue_head;
    while (cur->sleep_next && cur->sleep_next != p) {
        cur = cur->sleep_next;
    }
    if (cur->sleep_next == p) {
        cur->sleep_next = p->sleep_next;
        p->sleep_next = 0;
        p->sleep_deadline = 0;
    }
}

void timer_sleep_enqueue(process_t* p, uint32_t deadline) {
    if (!p) return;
    uint64_t f = irq_save();
    timer_sleep_dequeue_unlocked(p);
    p->sleep_deadline = deadline;
    p->sleep_next = 0;

    if (!sleep_queue_head || (int32_t)(deadline - sleep_queue_head->sleep_deadline) < 0) {
        p->sleep_next = sleep_queue_head;
        sleep_queue_head = p;
        irq_restore(f);
        return;
    }

    process_t* cur = sleep_queue_head;
    while (cur->sleep_next && (int32_t)(cur->sleep_next->sleep_deadline - deadline) <= 0) {
        cur = cur->sleep_next;
    }
    p->sleep_next = cur->sleep_next;
    cur->sleep_next = p;
    irq_restore(f);
}

void timer_sleep_dequeue(process_t* p) {
    if (!p) return;
    uint64_t f = irq_save();
    timer_sleep_dequeue_unlocked(p);
    irq_restore(f);
}

int timer_sleep_queue_count(void) {
    uint64_t f = irq_save();
    int count = 0;
    process_t* cur = sleep_queue_head;
    while (cur && count < MAX_PROCESSES + 4) {
        count++;
        cur = cur->sleep_next;
    }
    irq_restore(f);
    return count;
}

/* The profiler can make the timer faster; everything else still sees 100 ticks a second */
static uint32_t s_speed = 1, s_part;

static void set_rate(uint32_t hz) {
    uint32_t divisor = 1193182 / hz;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
}

void timer_set_speed(uint32_t factor) {
    uint64_t f = irq_save();
    if (factor != s_speed) {
        s_speed = factor;
        s_part = 0;
        set_rate(100 * factor);
    }
    irq_restore(f);
}

static void timer_callback(struct registers* regs) {
#if CONFIG_TRACE
    trace_timer(regs);
#endif
    (void) regs;
    if (++s_part < s_speed) return;
    s_part = 0;
    tick_count++;
    serial_log_tick();

    process_t* cur = scheduler_current();
    if (cur && !cur->is_kernel_task) {
        cur->cpu_ticks++;
        if (cur->group) {
            cur->group->cpu_ticks_total++;
        }
        if (cur->agent_id > 0) {
            agent_charge_cpu(cur->agent_id, 1);
        }
    } else {
        idle_tick_count++;
    }

    /* Process sorted sleep timer queue: wake tasks whose deadline has passed */
    int woke_any = 0;
    while (sleep_queue_head && (int32_t)(tick_count - sleep_queue_head->sleep_deadline) >= 0) {
        process_t* p = sleep_queue_head;
        sleep_queue_head = p->sleep_next;
        p->sleep_next = 0;
        p->sleep_deadline = 0;
        if (p->state == PROC_WAITING && !p->is_stopped && !p->uninterruptible_wait) {
            p->state = PROC_READY;
            p->wait_channel = 0;
            p->num_poll_channels = 0;
            woke_any = 1;
            TRACE(TR_SCHED, EV_WAKE, p->tid, 0);
        }
    }

    /* Process armed timerfds */
    timerfd_tick(tick_count);

    if (woke_any) {
        scheduler_request_preempt();
    }

    /* Process alarms */
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (p && p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && p->alarm_ticks > 0) {
            if (--p->alarm_ticks == 0) {
                sig_send(p, SIGALRM);
            }
        }
    }

    scheduler_tick(); /* no-op until scheduler_start() has been called */
}

uint32_t timer_get_ticks(void) {
    return tick_count;
}

uint32_t timer_get_idle_ticks(void) {
    return idle_tick_count;
}

void timer_install(uint32_t frequency) {
    register_interrupt_handler(32, &timer_callback);

    set_rate(frequency);
}
