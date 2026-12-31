#include "scheduler.h"
#include "tss.h"
#include "vmm.h"
#include "vga.h"
#include "serial.h"
#include "keyboard.h"
#include "bcache.h"
#include "blkdev.h"
#include "tty.h"
#include "fpu.h"
#include "console.h"
#include "signal.h"
#include "agent.h"
#include "stress.h"
#include "futex.h"
#include "timer.h"
#include "uaccess.h"
#include "vma.h"
#include "io.h"
#include "trace.h"

#define SWITCH_EVERY_N_TICKS 30 /* at 100Hz, ~0.3s per process's time slice */

extern void switch_task(uint64_t* old_rsp_store, uint64_t new_rsp);
extern volatile int g_irq_nesting;

static process_t* current = 0;
static uint32_t tick_counter = 0;
static volatile int preempt_requested = 0;
static int started = 0;
static uint64_t discard_rsp; /* landing spot for switch_task's "old rsp" when there's no real predecessor to save */

void scheduler_request_preempt(void) {
    preempt_requested = 1;
}

process_t* scheduler_current(void) { return current; }
int scheduler_is_started(void) { return started; }

/* Called and returns with interrupts off */
static void cpu_idle(void) {
    TRACE(TR_SCHED, EV_IDLE, 1, 0);
    asm volatile ("sti; hlt; cli");
    TRACE(TR_SCHED, EV_IDLE, 0, 0);
}

static int process_index(process_t* p) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (process_table_entry(i) == p) return i;
    return 0;
}

static process_t* pick_next_from(int idx) {
    for (int step = 1; step <= MAX_PROCESSES; step++) {
        int candidate = (idx + step) % MAX_PROCESSES;
        if (candidate == 0) continue;
        process_t* p = process_table_entry(candidate);
        if (p && p->state == PROC_READY && !p->is_stopped) {
            if (p->agent_id > 0 && !agent_is_runnable(p->agent_id) &&
                p->kmutex_held_count == 0 && !p->exiting && !p->term_sig) {
                if (!(p->sig_pending & (sigmask(SIGKILL) | sigmask(SIGTERM)))) {
                    continue;
                }
            }
            return p;
        }
    }
    process_t* p0 = process_table_entry(0);
    if (p0 && p0->state == PROC_READY) return p0;
    return 0;
}

static void enter_process(process_t* next) {
    TRACE_SWITCH(next);
    tss_set_kernel_stack(next->kernel_stack_top);
    vmm_switch(&next->as);
    if (!next->is_kernel_task) {
        wrmsr64(MSR_FS_BASE, next->fs_base);
    }
}

void wake_waiters_for(int pid) {
    process_t* exiting = process_find_by_pid(pid);
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (!p || p->state != PROC_WAITING || p->is_stopped || p->pid == pid) continue;
        if (p->wait_channel != 0) continue;

        int wake = 0;
        if (p->waiting_for_pid == pid) {
            wake = 1;
        } else if (p->waiting_for_pid == -1 && exiting && exiting->ppid == p->pid) {
            wake = 1;
        } else if (p->waiting_for_pid == 0 && exiting && exiting->ppid == p->pid && exiting->pgid == p->pgid) {
            wake = 1;
        } else if (p->waiting_for_pid < -1 && exiting && exiting->ppid == p->pid && exiting->pgid == -p->waiting_for_pid) {
            wake = 1;
        }
        if (wake) {
            TRACE(TR_SCHED, EV_WAKE, p->tid, 0);
            p->state = PROC_READY;
            p->waiting_for_pid = -999;
        }
    }
}

static int time_slice_for(process_t* p) {
    if (!p) return 10;
#ifdef MYOS_STRESS
    return stress_random_timeslice();
#endif
    int n = p->nice;
    if (n < -20) n = -20;
    if (n > 19) n = 19;
    int slice = 10 - (n / 2);
    if (slice < 2) slice = 2;
    return slice;
}

void scheduler_reap_zombie_threads(void) {
    if (in_interrupt()) return;
    for (int i = 1; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (p && p != current && p->state == PROC_ZOMBIE && p->group && p->tid != p->pid) {
            process_destroy(p);
        }
    }
}

void scheduler_yield(void) {
    if (!started || !current) return;
    if (current->kmutex_held_count == 0) {
        scheduler_reap_zombie_threads();
    }
    agent_killswitch_check_deferred();
    uint32_t f = irq_save();
    process_t* next = pick_next_from(process_index(current));
    if (!next || next == current) {
        irq_restore(f);
        return;
    }

    tick_counter = 0;
    process_t* prev = current;
    current = next;
    enter_process(next);
    fpu_switch(prev, next);
    switch_task(&prev->rsp, next->rsp);
    irq_restore(f);
}

void scheduler_tick(void) {
    if (!started || !current) return;
    /* Never preempt a task that is mid-exit (exiting/PROC_ZOMBIE) or mid-sleep (PROC_WAITING) */
    if (current && (current->state != PROC_READY || current->exiting)) return;

    agent_killswitch_check_deferred();

    serial_drain_to_tty();

    if (current && current->is_kernel_task) {
        process_t* next = pick_next_from(0);
        if (next && next != current) {
            tick_counter = 0;
            process_t* prev = current;
            current = next;
            enter_process(next);
            fpu_switch(prev, next);
            int saved_irq = g_irq_nesting;
            g_irq_nesting = 0;
            switch_task(&prev->rsp, next->rsp);
            g_irq_nesting = saved_irq;
            return;
        }
    }

    if (current && current->agent_id > 0 && !agent_is_runnable(current->agent_id) && current->kmutex_held_count == 0) {
        if (!(current->sig_pending & (sigmask(SIGKILL) | sigmask(SIGTERM)))) {
            int saved_irq = g_irq_nesting;
            g_irq_nesting = 0;
            scheduler_yield();
            g_irq_nesting = saved_irq;
            return;
        }
    }

    int slice = time_slice_for(current);
    if (!preempt_requested && ++tick_counter < (uint32_t)slice) return;
    preempt_requested = 0;
    tick_counter = 0;

    process_t* next = pick_next_from(process_index(current));
    if (!next || next == current) return;

    process_t* prev = current;
    current = next;
    enter_process(next);
    fpu_switch(prev, next);
    int saved_irq = g_irq_nesting;
    g_irq_nesting = 0;
    switch_task(&prev->rsp, next->rsp);
    g_irq_nesting = saved_irq;
}

void scheduler_start(void) {
    asm volatile ("cli");
    process_t* first = pick_next_from(0);
    if (!first) first = process_get_shell();
    current = first;
    enter_process(first);
    fpu_switch(NULL, first);
    started = 1;
    switch_task(&discard_rsp, first->rsp); /* never returns */

    for (;;) asm volatile ("hlt"); /* unreachable */
}

void scheduler_exit_current(int exit_status) {
    process_t* p = current;
    p->exiting = 1;
    int idx = process_index(p);
    int exiting_pid = p->pid;

    /* Handle futex robust list and clear_child_tid before unmapping address space */
    futex_handle_thread_exit(p);
    if (p->clear_child_tid) {
        int zero = 0;
        if (copy_to_user(p->clear_child_tid, &zero, sizeof(int)) == 0) {
            futex_wake((uint32_t*)p->clear_child_tid, 1, 0xFFFFFFFF);
        }
        p->clear_child_tid = 0;
    }

    int is_secondary = (p->group && p->group->num_threads > 1 && p->tid != p->pid);
    if (is_secondary) {
        p->group->num_threads--;
        if (p->agent_id > 0) {
            agent_thread_exited(p->agent_id);
            p->agent_id = 0;
        }
        p->exit_code = exit_status;
        p->state = PROC_ZOMBIE;
        p->as.pml4 = 0;
        p->vma_list = NULL;

        vmm_switch_to_kernel();
        wake_waiters_for(p->tid);
    } else {
        if (exiting_pid == 1) {
            bcache_sync();
        }

        console_on_process_exit(exiting_pid);

        if (p->exec_read_bytes > 0) {
            serial_printf("\n============================================================\n"
                          "[EXEC_BREAKDOWN] Process: %s (PID %d)\n"
                          "  Binary size       : %lu bytes\n"
                          "  1. Path lookup    : %lu cycles\n"
                          "  2. File read      : %lu cycles (%s / bcache: %lu hits, %lu misses)\n"
                          "  3. ELF mapping    : %lu cycles\n"
                          "  4. Page faults    : %lu faults, %lu cycles (bcache: %lu hits, %lu misses)\n"
                          "  Total Execve Cost : %lu cycles\n"
                          "============================================================\n\n",
                          p->name, p->pid, (unsigned long)p->exec_read_bytes,
                          (unsigned long)p->exec_lookup_cycles,
                          (unsigned long)p->exec_read_cycles,
                          blkdev_name(),
                          (unsigned long)p->exec_bcache_hits,
                          (unsigned long)p->exec_bcache_misses,
                          (unsigned long)p->exec_map_cycles,
                          (unsigned long)p->page_fault_count,
                          (unsigned long)p->page_fault_cycles,
                          (unsigned long)p->page_fault_bcache_hits,
                          (unsigned long)p->page_fault_bcache_misses,
                          (unsigned long)(p->exec_lookup_cycles + p->exec_read_cycles + p->exec_map_cycles));
        }

        /* Reparent children to PID 1 (init / shell) */
        for (int i = 0; i < MAX_PROCESSES; i++) {
            process_t* child = process_table_entry(i);
            if (child && child->state != PROC_UNUSED && child->ppid == exiting_pid) {
                child->ppid = 1;
            }
        }

        /* If there are any other threads in this group, mark them zombie and clean wait state */
        if (p->group) {
            for (int i = 0; i < MAX_PROCESSES; i++) {
                process_t* other = process_table_entry(i);
                if (other && other != p && other->group == p->group && other->state != PROC_UNUSED) {
                    timer_sleep_dequeue(other);
                    futex_remove_waiters_for_task(other);
                    if (other->active_wait_of) {
                        open_file_t* wof = other->active_wait_of;
                        other->active_wait_of = NULL;
                        open_file_unref(wof);
                    }
                    other->num_poll_channels = 0;
                    other->wait_channel = 0;
                    other->exit_code = exit_status;
                    other->state = PROC_ZOMBIE;
                    if (other->agent_id > 0) {
                        agent_thread_exited(other->agent_id);
                        other->agent_id = 0;
                    }
                }
            }
            p->group->num_threads = 0;

            /* Close all open descriptors */
            for (int i = 0; i < MAX_FDS; i++) {
                p->group->fd_flags[i] = 0;
                if (p->group->fds[i]) {
                    open_file_unref(p->group->fds[i]);
                    p->group->fds[i] = 0;
                }
            }
        } else {
            for (int i = 0; i < MAX_FDS; i++) {
                p->fd_flags[i] = 0;
                if (p->fds[i]) {
                    open_file_unref(p->fds[i]);
                    p->fds[i] = 0;
                }
            }
        }

        vmm_switch_to_kernel();

        /* Release user address space */
        if (p->group && !p->is_kernel_task && p->group->as.pml4 && p->group->tgid != 0) {
            vmm_destroy_address_space(&p->group->as);
            p->group->as.pml4 = 0;
            p->as.pml4 = 0;
        } else if (!p->group && !p->is_kernel_task && p->as.pml4) {
            vmm_destroy_address_space(&p->as);
            p->as.pml4 = 0;
        }

        if (p->group && p->group->vma_list) {
            vma_free_list(p->group->vma_list);
            p->group->vma_list = NULL;
            p->vma_list = NULL;
        } else if (!p->group && p->vma_list) {
            vma_free_list(p->vma_list);
            p->vma_list = NULL;
        }

        if (p->agent_id > 0) {
            agent_proc_exited(p->agent_id);
            p->agent_id = 0;
        }

        p->exit_code = exit_status;
        p->state = PROC_ZOMBIE;

        /* Restore TTY foreground group to parent if foreground group has no living processes */
        extern tty_t* global_tty;
        if (global_tty && global_tty->fg_pgid == p->pgid) {
            int any_alive = 0;
            for (int i = 0; i < MAX_PROCESSES; i++) {
                process_t* other = process_table_entry(i);
                if (other && other != p && other->state != PROC_UNUSED && other->state != PROC_ZOMBIE && other->pgid == p->pgid) {
                    any_alive = 1;
                    break;
                }
            }
            if (!any_alive) {
                process_t* parent_p = process_find_by_pid(p->ppid);
                if (parent_p) {
                    global_tty->fg_pgid = parent_p->pgid;
                } else {
                    global_tty->fg_pgid = 1;
                }
            }
        }

        process_t* parent = process_find_by_pid(p->ppid);
        if (parent) {
            sig_send(parent, SIGCHLD);
        }

        /* Adopt orphaned children into PID 1 */
        for (int i = 0; i < MAX_PROCESSES; i++) {
            process_t* child = process_table_entry(i);
            if (child && child != p && child->state != PROC_UNUSED && child->ppid == exiting_pid) {
                child->ppid = 1;
                if (child->state == PROC_ZOMBIE) {
                    process_t* init_p = process_find_by_pid(1);
                    if (init_p && init_p != p) {
                        sig_send(init_p, SIGCHLD);
                    }
                }
            }
        }

        wake_waiters_for(exiting_pid);
    }

    extern int g_kernel_shutting_down;
    if (exiting_pid == 1 && !g_kernel_shutting_down) {
        kprintf("\n[PANIC] Attempted to kill init! System halted.\n");
        bcache_sync();
        for (;;) { asm volatile ("cli; hlt"); }
    }

    asm volatile ("cli");
    process_t* next = pick_next_from(idx);
    while (!next) {
        serial_drain_to_tty();
        next = pick_next_from(idx);
        if (next) break;
        cpu_idle();
        next = pick_next_from(idx);
    }

    current = next;
    enter_process(next);
    fpu_switch(NULL, next);
    switch_task(&discard_rsp, next->rsp); /* p is gone -- nothing to save, never returns here */

    for (;;) asm volatile ("hlt"); /* unreachable */
}

static process_t* pick_owner_if_runnable(process_t* me, int owner_id) {
    if (owner_id <= 0) return 0;
    for (int i = 1; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (!p || p == me || p->state != PROC_READY || p->is_stopped) continue;
        int id = p->tid ? p->tid : p->pid;
        if (id != owner_id) continue;
        if (p->agent_id > 0 && !agent_is_runnable(p->agent_id) && p->kmutex_held_count == 0) {
            if (!(p->sig_pending & (sigmask(SIGKILL) | sigmask(SIGTERM)))) {
                return 0;
            }
        }
        return p;
    }
    return 0;
}

void scheduler_wait_or_idle_for_owner(process_t* me, int owner_id) {
    uint32_t f = irq_save();
    process_t* next = pick_owner_if_runnable(me, owner_id);
    if (!next) {
        next = pick_next_from(process_index(me));
    }
    if (next) {
        process_t* prev = me;
        current = next;
        enter_process(next);
        fpu_switch(prev, next);
        switch_task(&me->rsp, next->rsp);
        irq_restore(f);
    } else {
        while (me->state == PROC_WAITING) {
            serial_drain_to_tty();
            if (me->state != PROC_WAITING) break;
            cpu_idle();
        }
        irq_restore(f);
    }
}

void scheduler_wait_or_idle(process_t* me) {
    scheduler_wait_or_idle_for_owner(me, 0);
}

void scheduler_wait_for(int child_pid) {
    MIGHT_SLEEP("scheduler_wait_for");
    process_t* me = current;
    me->state = PROC_WAITING;
    me->waiting_for_pid = child_pid;
    scheduler_wait_or_idle(me);
    me->waiting_for_pid = -999;
    STRESS_PREEMPT("after_wait_for", 8);
}

void scheduler_sleep_waitpid_irq(int child_pid, uint64_t saved_flags) {
    process_t* me = current;
    me->state = PROC_WAITING;
    me->waiting_for_pid = child_pid;
    scheduler_wait_or_idle(me);
    me->waiting_for_pid = -999;
    irq_restore(saved_flags);
    STRESS_PREEMPT("after_wait_for", 8);
}

void scheduler_wait_channel(void* channel) {
    MIGHT_SLEEP("scheduler_wait_channel");
    process_t* me = current;
    me->state = PROC_WAITING;
    me->wait_channel = channel;
    scheduler_wait_or_idle(me);
    me->wait_channel = 0;
    me->num_poll_channels = 0;
    STRESS_PREEMPT("after_wait_channel", 8);
}

void scheduler_sleep_channel_irq(void* channel, uint64_t saved_flags) {
    process_t* me = current;
    me->state = PROC_WAITING;
    me->wait_channel = channel;
    scheduler_wait_or_idle(me);
    me->wait_channel = 0;
    me->num_poll_channels = 0;
    irq_restore(saved_flags);
    STRESS_PREEMPT("after_wait_channel", 8);
}

static volatile uint64_t s_wake_epoch = 0;

uint64_t scheduler_wake_epoch(void) {
    return s_wake_epoch;
}

void scheduler_wait_poll(void) {
    MIGHT_SLEEP("scheduler_wait_poll");
    process_t* me = current;
    if (!me) return;
    me->state = PROC_WAITING;
    me->wait_channel = 0;
    scheduler_wait_or_idle(me);
    me->wait_channel = 0;
    me->num_poll_channels = 0;
    STRESS_PREEMPT("after_wait_poll", 8);
}

void scheduler_sleep_poll_irq(uint64_t saved_flags) {
    process_t* me = current;
    if (!me) { irq_restore(saved_flags); return; }
    me->state = PROC_WAITING;
    me->wait_channel = 0;
    scheduler_wait_or_idle(me);
    me->wait_channel = 0;
    me->num_poll_channels = 0;
    irq_restore(saved_flags);
    STRESS_PREEMPT("after_wait_poll", 8);
}

void scheduler_wait_until(volatile int* flag, void* channel) {
    MIGHT_SLEEP("scheduler_wait_until");
    for (;;) {
        asm volatile ("cli");
        if (*flag) {
            if (current) {
                current->state = PROC_READY;
                current->wait_channel = 0;
                current->num_poll_channels = 0;
                current->uninterruptible_wait = 0;
            }
            asm volatile ("sti");
            return;
        }
        process_t* me = current;
        if (!started || !me) {
            asm volatile ("sti; hlt");
            continue;
        }
        STRESS_CHECK_SLEEP_COND(*flag != 0, "scheduler_wait_until");
        me->state = PROC_WAITING;
        me->wait_channel = channel;
        me->uninterruptible_wait = 1;
        process_t* next = pick_next_from(process_index(me));
        if (next) {
            process_t* prev = me;
            current = next;
            enter_process(next);
            fpu_switch(prev, next);
            switch_task(&me->rsp, next->rsp);
            me->state = PROC_READY;
            me->wait_channel = 0;
            me->num_poll_channels = 0;
            me->uninterruptible_wait = 0;
            asm volatile ("sti");
        } else {
            cpu_idle();
            me->state = PROC_READY;
            me->wait_channel = 0;
            me->num_poll_channels = 0;
            me->uninterruptible_wait = 0;
            asm volatile ("sti");
        }
    }
}

void scheduler_wake_channel(void* channel) {
    if (!channel) return;
    uint64_t wf = irq_save();
    s_wake_epoch++;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (!p || p->state != PROC_WAITING) continue;
        if (p->wait_channel == channel) {
            TRACE(TR_SCHED, EV_WAKE, p->tid, 0);
            p->state = PROC_READY;
            p->wait_channel = 0;
            p->num_poll_channels = 0;
            continue;
        }
        if (!p->uninterruptible_wait && p->wait_channel == 0) {
            for (int c = 0; c < p->num_poll_channels; c++) {
                if (p->poll_channels[c] == channel) {
                    TRACE(TR_SCHED, EV_WAKE, p->tid, 0);
                    p->state = PROC_READY;
                    p->wait_channel = 0;
                    p->num_poll_channels = 0;
                    break;
                }
            }
        }
    }
    irq_restore(wf);
    STRESS_PREEMPT("after_wake_channel", 8);
}

