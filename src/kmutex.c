#include "kmutex.h"
#include "vga.h"
#include "serial.h"
#include "scheduler.h"
#include "io.h"

#define MAX_REGISTERED_MUTEXES 16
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
    for (int i = 0; i < KMUTEX_MAX_WAITERS; i++) {
        m->waiters[i] = 0;
    }
    kmutex_register(m);
}

void kmutex_lock(kmutex_t* m) {
    if (!m) return;

    process_t* me = scheduler_current();
    int my_id = kmutex_self_id(me);

    for (;;) {
        uint64_t flags = irq_save();

        if (!m->locked) {
            m->locked = 1;
            m->depth = 1;
            m->owner_pid = my_id;
            irq_restore(flags);
            return;
        }

        /* Re-entrant acquisition by same thread (e.g., demand-paging fault during tmpfs_read/write) */
        if (m->owner_pid == my_id && me != 0) {
            m->depth++;
            irq_restore(flags);
            return;
        }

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

        /* Directed yield to the lock owner if runnable, preventing lock-convoy stalls behind spinners */
        scheduler_wait_or_idle_for_owner(me, m->owner_pid);

        if (me) {
            me->uninterruptible_wait = 0;
            me->wait_channel = 0;
        }

        /* Check direct handoff BEFORE restoring interrupts so another thread cannot race */
        if (m->locked && m->owner_pid == my_id && me != 0) {
            irq_restore(flags);
            return;
        }

        irq_restore(flags);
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
    irq_restore(flags);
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

    /* Wake next valid waiter in FIFO order */
    while (m->wait_count > 0) {
        process_t* waiter = m->waiters[m->wait_head];
        m->wait_head = (m->wait_head + 1) % KMUTEX_MAX_WAITERS;
        m->wait_count--;

        if (waiter && waiter != me && waiter->state != PROC_UNUSED && waiter->state != PROC_ZOMBIE) {
            /* Direct handoff: transfer lock ownership to waiter and wake it up */
            m->locked = 1;
            m->depth = 1;
            m->owner_pid = kmutex_self_id(waiter);
            waiter->state = PROC_READY;
            waiter->wait_channel = 0;
            waiter->uninterruptible_wait = 0;
            irq_restore(flags);
            return;
        }
    }

    /* No waiting processes: release lock */
    m->locked = 0;
    m->depth = 0;
    m->owner_pid = 0;
    irq_restore(flags);
}

int kmutex_is_locked(const kmutex_t* m) {
    return m ? m->locked : 0;
}

int kmutex_owner(const kmutex_t* m) {
    return m ? m->owner_pid : 0;
}

void kmutex_assert_none_held(void) {
    process_t* me = scheduler_current();
    if (!me || me->is_kernel_task) return;
    int my_pid = kmutex_self_id(me);

    for (int i = 0; i < registered_count; i++) {
        kmutex_t* m = registered_mutexes[i];
        if (m && m->locked && m->owner_pid == my_pid) {
            terminal_writestring("\n*** KERNEL PANIC [kmutex]: mutex held across syscall return or at exit! ***\n");
            kmutex_panic("mutex held at syscall return or process exit", m);
        }
    }
}

int kmutex_any_held_by_current(void) {
    process_t* me = scheduler_current();
    if (!me) return 0;
    int my_pid = kmutex_self_id(me);
    for (int i = 0; i < registered_count; i++) {
        kmutex_t* m = registered_mutexes[i];
        if (m && m->locked && m->owner_pid == my_pid) {
            return 1;
        }
    }
    return 0;
}
