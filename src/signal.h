#ifndef SIGNAL_H
#define SIGNAL_H

#include <stdint.h>
#include <stddef.h>
#include "idt.h"

#define SIGHUP     1
#define SIGINT     2
#define SIGQUIT    3
#define SIGILL     4
#define SIGTRAP    5
#define SIGABRT    6
#define SIGBUS     7
#define SIGFPE     8
#define SIGKILL    9
#define SIGUSR1    10
#define SIGSEGV    11
#define SIGUSR2    12
#define SIGPIPE    13
#define SIGALRM    14
#define SIGTERM    15
#define SIGSTKFLT  16
#define SIGCHLD    17
#define SIGCONT    18
#define SIGSTOP    19
#define SIGTSTP    20
#define SIGTTIN    21
#define SIGTTOU    22
#define SIGWINCH   28
#define NSIG       65

typedef uint64_t sigset_t;

#define sigmask(sig) (1ULL << ((sig) - 1))

#define SIG_DFL ((void (*)(int)) 0)
#define SIG_IGN ((void (*)(int)) 1)

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define SA_NOCLDSTOP 0x00000001
#define SA_SIGINFO   0x00000004
#define SA_ONSTACK   0x08000000
#define SA_RESTORER  0x04000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000

#define SS_ONSTACK   1
#define SS_DISABLE   2

typedef struct {
    void*  ss_sp;
    int    ss_flags;
    size_t ss_size;
} stack_t;

struct sigaction {
    void (*sa_handler)(int);
    unsigned long sa_flags;
    void (*sa_restorer)(void);
    sigset_t sa_mask;
};

/* Linux x86-64 mcontext gregs indices */
#define LREG_R8      0
#define LREG_R9      1
#define LREG_R10     2
#define LREG_R11     3
#define LREG_R12     4
#define LREG_R13     5
#define LREG_R14     6
#define LREG_R15     7
#define LREG_RDI     8
#define LREG_RSI     9
#define LREG_RBP     10
#define LREG_RBX     11
#define LREG_RDX     12
#define LREG_RAX     13
#define LREG_RCX     14
#define LREG_RSP     15
#define LREG_RIP     16
#define LREG_EFL     17
#define LREG_CSGSFS  18
#define LREG_ERR     19
#define LREG_TRAPNO  20
#define LREG_OLDMASK 21
#define LREG_CR2     22

/* Linux x86-64 siginfo_t (128 bytes) */
struct linux_siginfo {
    int32_t  si_signo;
    int32_t  si_errno;
    int32_t  si_code;
    int32_t  _pad0;
    uint64_t si_addr;
    uint8_t  _pad[104];
};

/* Linux x86-64 mcontext_t (256 bytes, matching glibc/musl/Go runtime offsets) */
struct linux_mcontext {
    uint64_t gregs[23];
    uint64_t fpregs;
    uint64_t __reserved1[8];
};

/* Linux x86-64 ucontext_t (uc_mcontext at offset 40, gregs[REG_RIP] at offset 168 = 0xa8) */
struct linux_ucontext {
    uint64_t              uc_flags;
    uint64_t              uc_link;
    stack_t               uc_stack;
    struct linux_mcontext uc_mcontext;
    sigset_t              uc_sigmask;
};

/* Linux x86-64 RT signal stack frame laid out at 16-byte aligned base (with pretcode at base-8) */
struct sigframe {
    uint64_t              ret_addr;
    struct linux_siginfo  info;
    struct linux_ucontext uc;
    uint8_t               fpu_state[512];
    uint8_t               trampoline[16];
};

struct process;

void signal_init_proc(struct process* p);
int sig_send(struct process* proc, int sig);
int sig_send_pid(int pid, int sig);
int signal_has_deliverable(struct process* proc);
void signal_handle_pending(struct registers* regs);

int sys_kill(int pid, int sig);
int sys_sigaction(int sig, const struct sigaction* act, struct sigaction* oldact);
int sys_sigprocmask(int how, const sigset_t* set, sigset_t* oldset);
int sys_sigreturn(struct registers* regs);
int sys_pause(void);
unsigned int sys_alarm(unsigned int seconds);

#endif
