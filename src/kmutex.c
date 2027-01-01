#include "kmutex.h"
#include "trace.h"
#include "vga.h"
#include "serial.h"
#include "scheduler.h"
#include "timer.h"
#include "io.h"
#include "stress.h"
#include <string.h>

#define MAX_REGISTERED_MUTEXES 128
static kmutex_t* registered_mutexes[MAX_REGISTERED_MUTEXES];
static int registered_count = 0;

static void kmutex_register(kmutex_t* m) {
    uint64_t flags = irq_save();
    for (int i = 0; i < registered_count; i++) {
        if (registered_mutexes[i] == m) {
            irq_restore(flags);
            return;
        }
    }
    if (registered_count < MAX_REGISTERED_MUTEXES) {
        registered_mutexes[registered_count++] = m;
    }
    irq_restore(flags);
}

void kmutex_destroy(kmutex_t* m) {
    if (!m) return;
    uint64_t flags = irq_save();
    for (int i = 0; i < registered_count; i++) {
        if (registered_mutexes[i] == m) {
            registered_mutexes[i] = registered_mutexes[registered_count - 1];
            registered_mutexes[registered_count - 1] = 0;
            registered_count--;
            break;
        }
    }
    irq_restore(flags);
}

static void kmutex_panic(const char* msg, kmutex_t* m) {
    serial_printf("\n*** KERNEL PANIC [kmutex]: %s (m=%p, locked=%d, owner=%d, name_ptr=%p) ***\n",
                  msg, m, m ? m->locked : -1, m ? m->owner_pid : -1, m ? (void*)m->name : 0);
    terminal_writestring("\n*** KERNEL PANIC [kmutex]: ");
    terminal_writestring(msg);
    if (m && m->name && (uint64_t)m->name >= 0xffffffff80000000ULL) {
        terminal_writestring(" (mutex: ");
        terminal_writestring(m->name);
        terminal_writestring(")");
    }
    terminal_writestring(" ***\nSystem halted.\n");

    asm volatile ("cli");
    for (;;) asm volatile ("hlt");
}

static inline int kmutex_self_id(process_t* me) {
    if (!me) return 0;
    return me->tid ? me->tid : me->pid;
}

void kmutex_init(kmutex_t* m, const char* name) {
    if (!m) return;
    m->locked = 0;
    m->depth = 0;
    m->owner_pid = 0;
    m->wait_head = 0;
    m->wait_tail = 0;
    m->wait_count = 0;
    m->name = name ? name : "unnamed";
    m->lock_tick = 0;
    m->max_held_ms = 0;
    m->warn_threshold_ms = KMUTEX_DEFAULT_WARN_MS;
    m->acquisitions = 0;
    m->contentions = 0;
    m->long_hold_warnings = 0;
    m->allow_long_hold = 0;
    for (int i = 0; i < KMUTEX_MAX_WAITERS; i++) {
        m->waiters[i] = 0;
    }
    kmutex_register(m);
}

void kmutex_begin_long_op(kmutex_t* m) {
    if (m) m->allow_long_hold = 1;
}

void kmutex_end_long_op(kmutex_t* m) {
    /* allow_long_hold remains set for the active lock acquisition until kmutex_unlock()
     * evaluates kmutex_record_release_duration() and clears it. */
    (void)m;
}

static void kmutex_record_release_duration(kmutex_t* m, int owner_id) {
    uint32_t now = timer_get_ticks();
    uint32_t elapsed_ticks = now - m->lock_tick;
    uint32_t held_ms = elapsed_ticks * 10U;
    if (held_ms > m->max_held_ms) {
        m->max_held_ms = held_ms;
    }
    if (!m->allow_long_hold && m->warn_threshold_ms > 0 && held_ms > m->warn_threshold_ms) {
        m->long_hold_warnings++;
        serial_printf("[kmutex] WARNING: mutex '%s' held for %u ms (> %u ms threshold) by tid=%d\n",
                      m->name ? m->name : "unnamed", held_ms, m->warn_threshold_ms, owner_id);
    }
}

static void kmutex_remove_waiter_locked(kmutex_t* m, process_t* target) {
    if (!m || !target || m->wait_count == 0) return;
    process_t* tmp[KMUTEX_MAX_WAITERS];
    int kept = 0;
    for (int i = 0; i < m->wait_count; i++) {
        int pos = (m->wait_head + i) % KMUTEX_MAX_WAITERS;
        if (m->waiters[pos] != target) {
            tmp[kept++] = m->waiters[pos];
        }
    }
    m->wait_head = 0;
    m->wait_tail = kept % KMUTEX_MAX_WAITERS;
    m->wait_count = kept;
    for (int i = 0; i < kept; i++) m->waiters[i] = tmp[i];
    for (int i = kept; i < KMUTEX_MAX_WAITERS; i++) m->waiters[i] = 0;
}

void kmutex_lock(kmutex_t* m) {
    if (!m) return;
    MIGHT_SLEEP("kmutex_lock");

    process_t* me = scheduler_current();
    int my_id = kmutex_self_id(me);
    int waited = 0;
    (void)waited;

    for (;;) {
        uint64_t flags = irq_save();

        if (!m->locked) {
            kmutex_remove_waiter_locked(m, me);
            m->locked = 1;
            m->depth = 1;
            m->owner_pid = my_id;
            m->lock_tick = timer_get_ticks();
            m->acquisitions++;
            m->last_lock_ra = __builtin_return_address(0);
            if (me) me->kmutex_held_count++;
            if (waited) TRACE(TR_LOCK, EV_LOCK_GOT, m, trace_text(m->name));
            irq_restore(flags);
            STRESS_LOCKDEP_ACQ(m->name);
            return;
        }

        /* Re-entrant acquisition by same thread (e.g., demand-paging fault during tmpfs_read/write) */
        if (m->owner_pid == my_id && me != 0) {
            kmutex_remove_waiter_locked(m, me);
            m->depth++;
            irq_restore(flags);
            return;
        }

        m->contentions++;
        TRACE(TR_LOCK, EV_LOCK_WAIT, m, trace_text(m->name));
        waited = 1;

        /* Enqueue calling thread onto wait queue (never duplicate an already-queued waiter) */
        int already_queued = 0;
        for (int i = 0; i < m->wait_count; i++) {
            int pos = (m->wait_head + i) % KMUTEX_MAX_WAITERS;
            if (m->waiters[pos] == me) {
                already_queued = 1;
                break;
            }
        }
        if (!already_queued) {
            if (m->wait_count >= KMUTEX_MAX_WAITERS) {
                irq_restore(flags);
                kmutex_panic("wait queue capacity exceeded", m);
                return;
            }
            m->waiters[m->wait_tail] = me;
            m->wait_tail = (m->wait_tail + 1) % KMUTEX_MAX_WAITERS;
            m->wait_count++;
        }

        if (me) {
            me->state = PROC_WAITING;
            me->wait_channel = m;
            me->uninterruptible_wait = 1;
        }

        STRESS_CHECK_SLEEP_COND(!m->locked, "kmutex_lock");

        /* Directed yield to the lock owner if runnable, preventing lock-convoy stalls behind spinners */
        scheduler_wait_or_idle_for_owner(me, m->owner_pid);

        if (me) {
            me->uninterruptible_wait = 0;
            me->wait_channel = 0;
        }

        /* Check direct handoff BEFORE restoring interrupts so another thread cannot race */
        if (m->locked && m->owner_pid == my_id && me != 0) {
            kmutex_remove_waiter_locked(m, me);
            TRACE(TR_LOCK, EV_LOCK_GOT, m, trace_text(m->name));
            irq_restore(flags);
            STRESS_LOCKDEP_ACQ(m->name);
            return;
        }

        kmutex_remove_waiter_locked(m, me);
        irq_restore(flags);
        STRESS_PREEMPT("kmutex_retry", 8);
    }
}

int kmutex_trylock(kmutex_t* m) {
    if (!m) return 0;
    uint64_t flags = irq_save();
    if (m->locked) {
        irq_restore(flags);
        return 0;
    }
    process_t* me = scheduler_current();
    m->locked = 1;
    m->depth = 1;
    m->owner_pid = kmutex_self_id(me);
    m->lock_tick = timer_get_ticks();
    m->acquisitions++;
    if (me) me->kmutex_held_count++;
    irq_restore(flags);
    STRESS_LOCKDEP_ACQ(m->name);
    return 1;
}

void kmutex_unlock(kmutex_t* m) {
    if (!m) return;

    uint64_t flags = irq_save();

    process_t* me = scheduler_current();
    int my_id = kmutex_self_id(me);

    if (!m->locked) {
        irq_restore(flags);
        kmutex_panic("attempt to unlock unlocked mutex", m);
        return;
    }

    if (me != 0 && m->owner_pid != my_id) {
        irq_restore(flags);
        kmutex_panic("attempt to unlock mutex owned by different PID", m);
        return;
    }

    if (m->depth > 1) {
        m->depth--;
        irq_restore(flags);
        return;
    }

    kmutex_record_release_duration(m, my_id);
    m->allow_long_hold = 0;
    if (me && me->kmutex_held_count > 0) me->kmutex_held_count--;
    STRESS_LOCKDEP_REL(m->name);

    /* Wake next valid waiter in FIFO order */
    while (m->wait_count > 0) {
        process_t* waiter = m->waiters[m->wait_head];
        m->wait_head = (m->wait_head + 1) % KMUTEX_MAX_WAITERS;
        m->wait_count--;

        if (waiter && waiter != me && waiter->state == PROC_WAITING && waiter->wait_channel == m) {
            /* Direct handoff: transfer lock ownership ONLY to a waiter still sleeping on this mutex */
            m->locked = 1;
            m->depth = 1;
            m->owner_pid = kmutex_self_id(waiter);
            m->lock_tick = timer_get_ticks();
            m->acquisitions++;
            waiter->kmutex_held_count++;
            waiter->state = PROC_READY;
            waiter->wait_channel = 0;
            waiter->uninterruptible_wait = 0;
            irq_restore(flags);
            STRESS_PREEMPT("after_kmutex_unlock_handoff", 8);
            return;
        }
    }

    /* No waiting processes: release lock */
    m->locked = 0;
    m->depth = 0;
    m->owner_pid = 0;
    irq_restore(flags);
    STRESS_PREEMPT("after_kmutex_unlock", 8);
}

int kmutex_is_locked(const kmutex_t* m) {
    return m ? m->locked : 0;
}

int kmutex_owner(const kmutex_t* m) {
    return m ? m->owner_pid : 0;
}

void kmutex_assert_none_held_by(process_t* target) {
    if (!target || target->is_kernel_task) return;
#ifndef MYOS_STRESS /* there the owners of all mutexes are compared, in case the count is wrong */
    if (target->kmutex_held_count == 0) return;
#endif
    int target_id = kmutex_self_id(target);

    uint64_t flags = irq_save();
    for (int i = 0; i < registered_count; i++) {
        kmutex_t* m = registered_mutexes[i];
        if (m && m->locked && m->owner_pid == target_id) {
            irq_restore(flags);
            serial_printf("\n*** [kmutex] assert_none_held_by(ra=%p): pid=%d tid=%d syscall=%lu held_cnt=%d m->depth=%d lock_ra=%p ***\n",
                          __builtin_return_address(0), target->pid, target->tid, (unsigned long)target->current_syscall,
                          target->kmutex_held_count, m->depth, m->last_lock_ra);
            terminal_writestring("\n*** KERNEL PANIC [kmutex]: mutex held across syscall return or at exit! ***\n");
            kmutex_panic("mutex held at syscall return or process exit", m);
        }
    }
    irq_restore(flags);
}

void kmutex_assert_none_held(void) {
    kmutex_assert_none_held_by(scheduler_current());
}

int kmutex_any_held_by_current(void) {
    process_t* me = scheduler_current();
    if (!me) return 0;
    if (me->kmutex_held_count > 0) return 1;
    int my_pid = kmutex_self_id(me);
    uint64_t flags = irq_save();
    for (int i = 0; i < registered_count; i++) {
        kmutex_t* m = registered_mutexes[i];
        if (m && m->locked && m->owner_pid == my_pid) {
            irq_restore(flags);
            return 1;
        }
    }
    irq_restore(flags);
    return 0;
}

static void km_append_str(char* buf, size_t* pos, size_t cap, const char* s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    buf[*pos] = '\0';
}

static void km_append_u32(char* buf, size_t* pos, size_t cap, uint32_t v) {
    char tmp[16];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else { while (v > 0 && n < 15) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    buf[*pos] = '\0';
}

int kmutex_format_stats(char* buf, size_t cap) {
    if (!buf || cap < 2) return 0;
    size_t pos = 0;
    buf[0] = '\0';
    km_append_str(buf, &pos, cap, "uninterruptible_sites: kmutex_lock scheduler_wait_until\n");
    km_append_str(buf, &pos, cap, "name\tlocked\towner\tacqs\tcontends\tmax_ms\twarnings\n");
    uint64_t f = irq_save();
    for (int i = 0; i < registered_count; i++) {
        kmutex_t* m = registered_mutexes[i];
        if (!m) continue;
        km_append_str(buf, &pos, cap, m->name ? m->name : "unnamed");
        km_append_str(buf, &pos, cap, "\t");
        km_append_u32(buf, &pos, cap, (uint32_t)m->locked);
        km_append_str(buf, &pos, cap, "\t");
        km_append_u32(buf, &pos, cap, (uint32_t)(m->owner_pid > 0 ? m->owner_pid : 0));
        km_append_str(buf, &pos, cap, "\t");
        km_append_u32(buf, &pos, cap, m->acquisitions);
        km_append_str(buf, &pos, cap, "\t");
        km_append_u32(buf, &pos, cap, m->contentions);
        km_append_str(buf, &pos, cap, "\t");
        km_append_u32(buf, &pos, cap, m->max_held_ms);
        km_append_str(buf, &pos, cap, "\t");
        km_append_u32(buf, &pos, cap, m->long_hold_warnings);
        km_append_str(buf, &pos, cap, "\n");
    }
    irq_restore(f);
    return (int)pos;
}
