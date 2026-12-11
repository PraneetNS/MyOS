#include "signal.h"
#include "process.h"
#include "scheduler.h"
#include "errno.h"
#include "serial.h"
#include "uaccess.h"
#include "timer.h"
#include "fpu.h"
#include <string.h>

#define UC_FP_XSTATE 1u
#define FP_XSTATE_MAGIC1 0x46505853u
#define FP_XSTATE_MAGIC2 0x46505845u
#define FP_LEGACY_SIZE 512
#define FP_SW_RESERVED_OFFSET 464
#define AMD64_RED_ZONE_SIZE 128

struct signal_xstate_info {
    uint32_t magic;
    uint32_t extended_size;
    uint64_t features;
    uint32_t state_size;
    uint32_t reserved[7];
};

static size_t signal_fp_size(void) {
    return fpu_state_size() + (fpu_has_xsave() ? sizeof(uint32_t) : 0);
}

static int signal_save_fp(process_t* p, void* user_state) {
    uint8_t state[FPU_STATE_CAPACITY + sizeof(uint32_t)];
    size_t size = fpu_state_size();
    fpu_save(p);
    memcpy(state, fpu_get_state_ptr(p), size);
    if (fpu_has_xsave()) {
        struct signal_xstate_info info = {
            .magic = FP_XSTATE_MAGIC1,
            .extended_size = size + sizeof(uint32_t),
            .features = fpu_xfeatures(),
            .state_size = size,
        };
        uint32_t end_magic = FP_XSTATE_MAGIC2;
        memcpy(state + FP_SW_RESERVED_OFFSET, &info, sizeof(info));
        memcpy(state + size, &end_magic, sizeof(end_magic));
    }
    return copy_to_user(user_state, state, signal_fp_size());
}

static int signal_restore_fp(process_t* p, const struct linux_ucontext* context) {
    uint64_t user_state = context->uc_mcontext.fpregs;
    if (!user_state) return 0;
    uint8_t state[FPU_STATE_CAPACITY + sizeof(uint32_t)];
    size_t size = FP_LEGACY_SIZE;
    if (context->uc_flags & UC_FP_XSTATE) {
        if (!fpu_has_xsave() || user_state % FPU_STATE_ALIGNMENT) return -EFAULT;
        size = fpu_state_size();
        if (copy_from_user(state, (const void*)user_state, signal_fp_size()) != 0) return -EFAULT;
        struct signal_xstate_info info;
        uint32_t end_magic;
        memcpy(&info, state + FP_SW_RESERVED_OFFSET, sizeof(info));
        memcpy(&end_magic, state + size, sizeof(end_magic));
        if (info.magic != FP_XSTATE_MAGIC1 || info.extended_size != signal_fp_size() ||
            info.state_size != size || info.features != fpu_xfeatures() ||
            end_magic != FP_XSTATE_MAGIC2) return -EFAULT;
    } else if (copy_from_user(state, (const void*)user_state, size) != 0) {
        return -EFAULT;
    }
    return fpu_set_signal_state(p, state, size) == 0 ? 0 : -EFAULT;
}
#include "agent.h"
#include "epoll.h"

typedef enum {
    ACT_TERM,
    ACT_IGN,
    ACT_STOP,
    ACT_CONT
} default_act_t;

static default_act_t get_default_action(int sig) {
    switch (sig) {
        case SIGCHLD:
            return ACT_IGN;
        case SIGSTOP:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
            return ACT_STOP;
        case SIGCONT:
            return ACT_CONT;
        default:
            return ACT_TERM;
    }
}

void signal_init_proc(process_t* p) {
    if (!p) return;
    p->sig_pending = 0;
    p->sig_blocked = 0;
    p->saved_sigmask = 0;
    p->has_saved_sigmask = 0;
    p->alarm_ticks = 0;
    p->is_stopped = 0;
    p->stopped_reported = 0;
    p->stop_sig = 0;
    p->term_sig = 0;
    for (int i = 0; i < NSIG; i++) {
        p->sig_actions[i].sa_handler = SIG_DFL;
        p->sig_actions[i].sa_mask = 0;
        p->sig_actions[i].sa_flags = 0;
        p->sig_actions[i].sa_restorer = 0;
    }
}

int sig_send(process_t* proc, int sig) {
    if (!proc || proc->state == PROC_UNUSED || proc->state == PROC_ZOMBIE) {
        return -ESRCH;
    }
    if (sig <= 0 || sig >= NSIG) {
        return -EINVAL;
    }

    serial_printf("[signal] sending signal %d to PID %d (%s)\n", sig, proc->pid, proc->name);

    if (sig == SIGCONT) {
        proc->sig_pending &= ~(sigmask(SIGSTOP) | sigmask(SIGTSTP) | sigmask(SIGTTIN) | sigmask(SIGTTOU));
        if (proc->is_stopped) {
            proc->is_stopped = 0;
            proc->state = PROC_READY;
            serial_printf("[signal] PID %d resumed by SIGCONT\n", proc->pid);
        }
    } else if (sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) {
        proc->sig_pending &= ~sigmask(SIGCONT);
    }

    proc->sig_pending |= sigmask(sig);
    signalfd_notify_signal(proc);

    /* Wake up waiting process if deliverable (never prematurely wake uninterruptible kmutex/disk-IO waits) */
    if (proc->state == PROC_WAITING && !proc->uninterruptible_wait) {
        if (!proc->is_stopped || sig == SIGKILL || sig == SIGTERM || sig == SIGINT || sig == SIGQUIT) {
            if ((proc->sig_pending & ~proc->sig_blocked) != 0) {
                if (proc->is_stopped) {
                    proc->is_stopped = 0;
                }
                proc->state = PROC_READY;
                proc->wait_channel = 0;
                proc->num_poll_channels = 0;
                timer_sleep_dequeue(proc);
            }
        }
    }

    return 0;
}

int sig_send_pid(int pid, int sig) {
    if (sig < 0 || sig >= NSIG) return -EINVAL;

    process_t* me = scheduler_current();
    int count = 0;

    if (pid > 0) {
        process_t* p = process_find_by_pid(pid);
        if (!p) return -ESRCH;
        if (me && me->agent_id > 0 && p->agent_id != me->agent_id) {
            agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "kill outside sandbox denied");
            return -ESRCH;
        }
        if (sig == 0) return 0;
        return sig_send(p, sig);
    }

    int target_pgid = (pid == 0) ? (me ? me->pgid : 0) : -pid;

    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) continue;
        if (me && me->agent_id > 0 && p->agent_id != me->agent_id) continue;

        if (pid == -1) {
            if (p->pid > 1) {
                if (sig != 0) sig_send(p, sig);
                count++;
            }
        } else {
            if (p->pgid == target_pgid) {
                if (sig != 0) sig_send(p, sig);
                count++;
            }
        }
    }

    if (count == 0 && pid != -1) return -ESRCH;
    return 0;
}

int signal_has_deliverable(process_t* proc) {
    if (!proc) return 0;
    sigset_t del = proc->sig_pending & ~proc->sig_blocked;
    if (!del) return 0;

    for (int s = 1; s < NSIG; s++) {
        if (del & sigmask(s)) {
            struct sigaction* sa = &proc->sig_actions[s];
            if (sa->sa_handler == SIG_IGN) continue;
            if (sa->sa_handler == SIG_DFL && get_default_action(s) == ACT_IGN) continue;
            return 1;
        }
    }
    return 0;
}

void signal_handle_pending(struct registers* regs) {
    if ((regs->cs & 3) != 3) return;

    process_t* me = scheduler_current();
    if (!me || me->is_kernel_task || me->state == PROC_ZOMBIE || me->state == PROC_UNUSED)
        return;

    sigset_t deliverable = me->sig_pending & ~me->sig_blocked;
    if (!deliverable) return;

    int sig = 0;
    for (int s = 1; s < NSIG; s++) {
        if (deliverable & sigmask(s)) {
            struct sigaction* sa = &me->sig_actions[s];
            if (sa->sa_handler == SIG_IGN) {
                me->sig_pending &= ~sigmask(s);
                continue;
            }
            if (sa->sa_handler == SIG_DFL && get_default_action(s) == ACT_IGN) {
                me->sig_pending &= ~sigmask(s);
                continue;
            }
            sig = s;
            break;
        }
    }
    if (sig == 0) return;

    me->sig_pending &= ~sigmask(sig);
    struct sigaction* sa = &me->sig_actions[sig];

    if (sa->sa_handler == SIG_IGN) {
        serial_printf("[signal] PID %d ignored signal %d\n", me->pid, sig);
        return;
    }

    if (sa->sa_handler == SIG_DFL) {
        default_act_t def = get_default_action(sig);
        if (def == ACT_IGN) return;
        if (def == ACT_CONT) return;
        if (def == ACT_STOP) {
            serial_printf("[signal] PID %d (%s) stopped by signal %d\n", me->pid, me->name, sig);
            me->is_stopped = 1;
            me->stopped_reported = 0;
            me->stop_sig = sig;
            me->state = PROC_WAITING;
            process_t* parent = process_find_by_pid(me->ppid);
            if (parent) {
                sig_send(parent, SIGCHLD);
            }
            wake_waiters_for(me->pid);
            while (me->is_stopped && me->state == PROC_WAITING) {
                scheduler_yield();
            }
            if (me->sig_pending & (sigmask(SIGKILL) | sigmask(SIGTERM) | sigmask(SIGINT) | sigmask(SIGQUIT))) {
                signal_handle_pending(regs);
            }
            return;
        }

        /* ACT_TERM: mark exiting/term_sig BEFORE printing or notifying parent so a
         * timer IRQ on a killed agent can never freeze this task mid-termination! */
        me->term_sig = sig;
        me->exiting = 1;
        serial_printf("[signal] PID %d (%s) terminated by signal %d (default action)\n",
                      me->pid, me->name, sig);
        process_t* parent = process_find_by_pid(me->ppid);
        if (parent) {
            sig_send(parent, SIGCHLD);
        }
        scheduler_exit_current(128 + sig);
        return;
    }

    /* Deliver to user-space handler */
    serial_printf("[signal] delivering signal %d to PID %d handler %p\n",
                  sig, me->pid, sa->sa_handler);

    /* Align SysV stack frame: (sp + 8) is 16-byte aligned at handler entry */
    uint64_t sp = regs->rsp - AMD64_RED_ZONE_SIZE;
    if ((sa->sa_flags & SA_ONSTACK) && me->sigaltstack.ss_sp && !(me->sigaltstack.ss_flags & SS_DISABLE)) {
        uint64_t ss_start = (uint64_t) me->sigaltstack.ss_sp;
        uint64_t ss_end = ss_start + me->sigaltstack.ss_size;
        if (regs->rsp < ss_start || regs->rsp >= ss_end) {
            sp = ss_end;
        }
    }
    if (!(sa->sa_flags & SA_ONSTACK) && sp >= 0x00007fffffffffffULL) {
        sp &= ~15ULL;
    }
    uint64_t fp_base = (sp - signal_fp_size()) & ~(uint64_t)(FPU_STATE_ALIGNMENT - 1);
    uint64_t info_base = (fp_base - (sizeof(struct sigframe) - sizeof(uint64_t))) & ~15ULL;
    sp = info_base - sizeof(uint64_t);

    struct sigframe kframe;
    memset(&kframe, 0, sizeof(kframe));

    sigset_t old_mask = me->has_saved_sigmask ? me->saved_sigmask : me->sig_blocked;
    if (me->has_saved_sigmask) {
        me->sig_blocked = me->saved_sigmask;
        me->has_saved_sigmask = 0;
    }

    kframe.info.si_signo = sig;
    kframe.info.si_errno = 0;
    kframe.info.si_code = (sig == SIGSEGV || sig == SIGBUS) ? 1 /* SEGV_MAPERR */ : 0;
    kframe.info.si_addr = (sig == SIGSEGV || sig == SIGBUS || sig == SIGFPE || sig == SIGILL) ? me->fault_addr : 0;

    kframe.uc.uc_flags = fpu_has_xsave() ? UC_FP_XSTATE : 0;
    kframe.uc.uc_link = 0;
    kframe.uc.uc_stack = me->sigaltstack;
    kframe.uc.uc_sigmask = old_mask;

    kframe.uc.uc_mcontext.gregs[LREG_R8]      = regs->r8;
    kframe.uc.uc_mcontext.gregs[LREG_R9]      = regs->r9;
    kframe.uc.uc_mcontext.gregs[LREG_R10]     = regs->r10;
    kframe.uc.uc_mcontext.gregs[LREG_R11]     = regs->r11;
    kframe.uc.uc_mcontext.gregs[LREG_R12]     = regs->r12;
    kframe.uc.uc_mcontext.gregs[LREG_R13]     = regs->r13;
    kframe.uc.uc_mcontext.gregs[LREG_R14]     = regs->r14;
    kframe.uc.uc_mcontext.gregs[LREG_R15]     = regs->r15;
    kframe.uc.uc_mcontext.gregs[LREG_RDI]     = regs->rdi;
    kframe.uc.uc_mcontext.gregs[LREG_RSI]     = regs->rsi;
    kframe.uc.uc_mcontext.gregs[LREG_RBP]     = regs->rbp;
    kframe.uc.uc_mcontext.gregs[LREG_RBX]     = regs->rbx;
    kframe.uc.uc_mcontext.gregs[LREG_RDX]     = regs->rdx;
    kframe.uc.uc_mcontext.gregs[LREG_RAX]     = regs->rax;
    kframe.uc.uc_mcontext.gregs[LREG_RCX]     = regs->rcx;
    kframe.uc.uc_mcontext.gregs[LREG_RSP]     = regs->rsp;
    kframe.uc.uc_mcontext.gregs[LREG_RIP]     = regs->rip;
    kframe.uc.uc_mcontext.gregs[LREG_EFL]     = regs->rflags;
    kframe.uc.uc_mcontext.gregs[LREG_CSGSFS]  = (regs->cs & 0xFFFFULL);
    kframe.uc.uc_mcontext.gregs[LREG_ERR]     = regs->err_code;
    kframe.uc.uc_mcontext.gregs[LREG_TRAPNO]  = regs->int_no;
    kframe.uc.uc_mcontext.gregs[LREG_OLDMASK] = old_mask;
    kframe.uc.uc_mcontext.gregs[LREG_CR2]     = me->fault_addr;
    kframe.uc.uc_mcontext.fpregs = fp_base;

    /* Trampoline: mov $15, %rax (__NR_rt_sigreturn); syscall; int $0x80 */
    kframe.trampoline[0] = 0x48;
    kframe.trampoline[1] = 0xC7;
    kframe.trampoline[2] = 0xC0;
    kframe.trampoline[3] = 15; /* __NR_rt_sigreturn */
    kframe.trampoline[4] = 0x00;
    kframe.trampoline[5] = 0x00;
    kframe.trampoline[6] = 0x00;
    kframe.trampoline[7] = 0x0F; /* syscall */
    kframe.trampoline[8] = 0x05;
    kframe.trampoline[9] = 0xCD; /* int $0x80 */
    kframe.trampoline[10] = 0x80;
    kframe.trampoline[11] = 0x0F;
    kframe.trampoline[12] = 0x0B;

    if ((sa->sa_flags & SA_RESTORER) && sa->sa_restorer) {
        kframe.ret_addr = (uint64_t) sa->sa_restorer;
    } else {
        kframe.ret_addr = sp + (uint64_t) offsetof(struct sigframe, trampoline);
    }

    if (signal_save_fp(me, (void*)fp_base) != 0 ||
        copy_to_user((void*)sp, &kframe, sizeof(kframe)) != 0) {
        serial_printf("[signal] PID %d stack fault building signal frame\n", me->pid);
        scheduler_exit_current(139);
        return;
    }

    regs->rsp = sp;
    regs->rip = (uint64_t) sa->sa_handler;
    regs->rdi = (uint64_t) sig;
    regs->rsi = (sa->sa_flags & SA_SIGINFO) ? (sp + (uint64_t) offsetof(struct sigframe, info)) : 0;
    regs->rdx = (sa->sa_flags & SA_SIGINFO) ? (sp + (uint64_t) offsetof(struct sigframe, uc)) : 0;

    me->sig_blocked |= sa->sa_mask;
    if (!(sa->sa_flags & SA_NODEFER)) {
        me->sig_blocked |= sigmask(sig);
    }
}

int sys_kill(int pid, int sig) {
    return sig_send_pid(pid, sig);
}

int sys_sigaction(int sig, const struct sigaction* act, struct sigaction* oldact) {
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
        return -EINVAL;
    }

    process_t* me = scheduler_current();
    if (!me) return -ESRCH;

    if (oldact) {
        if (copy_to_user(oldact, &me->sig_actions[sig], sizeof(struct sigaction)) != 0)
            return -EFAULT;
    }

    if (act) {
        struct sigaction new_act;
        if (copy_from_user(&new_act, act, sizeof(struct sigaction)) != 0)
            return -EFAULT;
        me->sig_actions[sig] = new_act;
    }

    return 0;
}

int sys_sigprocmask(int how, const sigset_t* set, sigset_t* oldset) {
    process_t* me = scheduler_current();
    if (!me) return -ESRCH;

    if (oldset) {
        if (copy_to_user(oldset, &me->sig_blocked, sizeof(sigset_t)) != 0)
            return -EFAULT;
    }

    if (set) {
        sigset_t new_set;
        if (copy_from_user(&new_set, set, sizeof(sigset_t)) != 0)
            return -EFAULT;

        if (how == SIG_BLOCK) {
            me->sig_blocked |= new_set;
        } else if (how == SIG_UNBLOCK) {
            me->sig_blocked &= ~new_set;
        } else if (how == SIG_SETMASK) {
            me->sig_blocked = new_set;
        } else {
            return -EINVAL;
        }
        me->sig_blocked &= ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
    }

    return 0;
}

int sys_sigreturn(struct registers* regs) {
    process_t* me = scheduler_current();
    if (!me) return -ESRCH;

    struct linux_ucontext* u_uc = (struct linux_ucontext*)(regs->rsp + sizeof(struct linux_siginfo));
    struct linux_ucontext uc;
    if (copy_from_user(&uc, u_uc, sizeof(struct linux_ucontext)) != 0) {
        return -EFAULT;
    }

    uint64_t new_rip = uc.uc_mcontext.gregs[LREG_RIP];
    uint64_t new_rsp = uc.uc_mcontext.gregs[LREG_RSP];
    if (new_rip >= 0x0000800000000000ULL || new_rsp >= 0x0000800000000000ULL) {
        return -EFAULT;
    }
    if (signal_restore_fp(me, &uc) != 0) return -EFAULT;

    regs->r8  = uc.uc_mcontext.gregs[LREG_R8];
    regs->r9  = uc.uc_mcontext.gregs[LREG_R9];
    regs->r10 = uc.uc_mcontext.gregs[LREG_R10];
    regs->r11 = uc.uc_mcontext.gregs[LREG_R11];
    regs->r12 = uc.uc_mcontext.gregs[LREG_R12];
    regs->r13 = uc.uc_mcontext.gregs[LREG_R13];
    regs->r14 = uc.uc_mcontext.gregs[LREG_R14];
    regs->r15 = uc.uc_mcontext.gregs[LREG_R15];
    regs->rdi = uc.uc_mcontext.gregs[LREG_RDI];
    regs->rsi = uc.uc_mcontext.gregs[LREG_RSI];
    regs->rbp = uc.uc_mcontext.gregs[LREG_RBP];
    regs->rbx = uc.uc_mcontext.gregs[LREG_RBX];
    regs->rdx = uc.uc_mcontext.gregs[LREG_RDX];
    regs->rax = uc.uc_mcontext.gregs[LREG_RAX];
    regs->rcx = uc.uc_mcontext.gregs[LREG_RCX];
    regs->rsp = new_rsp;
    regs->rip = new_rip;
    regs->rflags = (uc.uc_mcontext.gregs[LREG_EFL] & 0x003F0CD5ULL) | 0x202ULL;

    me->sig_blocked = uc.uc_sigmask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));

    serial_printf("[signal] PID %d sigreturn restored rip=0x%016lx rsp=0x%016lx\n",
                  me->pid, regs->rip, regs->rsp);
    return 0;
}

int sys_pause(void) {
    process_t* me = scheduler_current();
    if (!me) return -ESRCH;
    while (!signal_has_deliverable(me)) {
        scheduler_wait_channel(&me->sig_pending);
    }
    return -EINTR;
}

unsigned int sys_alarm(unsigned int seconds) {
    process_t* me = scheduler_current();
    if (!me) return 0;

    uint32_t old_remaining = (me->alarm_ticks + 99) / 100;
    me->alarm_ticks = seconds * 100;
    return old_remaining;
}
