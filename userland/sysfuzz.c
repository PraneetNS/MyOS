#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <agent.h>
#include <myos_syscalls.h>

#define CANARY_PATH "/canary.txt"
#define CANARY_DATA "SECRET_CANARY_INTEGRITY_TOKEN_12345\n"

static int sys_symlink(const char* target, const char* linkpath) {
    long ret;
    asm volatile (
        "mov $88, %%rax\n\t"
        "mov %1, %%rdi\n\t"
        "mov %2, %%rsi\n\t"
        "syscall\n\t"
        "mov %%rax, %0\n\t"
        : "=r"(ret)
        : "g"(target), "g"(linkpath)
        : "rcx", "r11", "memory"
    );
    return (int) ret;
}

/* Deterministic 64-bit xorshift PRNG */
static uint64_t s_prng_state = 0x853c49e6748fea9bULL;

static uint64_t prng_next(void) {
    uint64_t x = s_prng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    s_prng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static uint64_t prng_range(uint64_t min, uint64_t max) {
    if (min >= max) return min;
    return min + (prng_next() % (max - min + 1));
}

static int read_free_frames(void) {
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) {
        printf("[sysfuzz-debug] read_free_frames: open /proc/meminfo failed (errno=%d)\n", errno);
        return -1;
    }
    char buf[512];
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        printf("[sysfuzz-debug] read_free_frames: read returned %d\n", n);
        return -1;
    }
    buf[n] = '\0';
    char* p = strstr(buf, "FramesFree:");
    if (!p) {
        printf("[sysfuzz-debug] read_free_frames: no FramesFree in buf:\n%s\n", buf);
        return -1;
    }
    p += 11;
    while (*p == ' ' || *p == '\t') p++;
    return atoi(p);
}

/* Known Linux & MyOS syscall numbers to fuzz */
static const uint64_t s_syscall_numbers[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 18, 19, 20,
    21, 22, 23, 24, 25, 26, 28, 32, 33, 34, 35, 37, 38, 39, 41, 42, 43, 44,
    45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 61, 63, 72, 73, 74, 75,
    76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93,
    94, 95, 96, 97, 99, 100, 102, 104, 107, 108, 109, 110, 111, 112,
    137, 138, 186, 202, 213, 217, 218, 228, 229, 230, 232, 233, 234, 257, 258, 260, 262,
    263, 264, 265, 266, 267, 268, 269, 270, 271, 273, 274, 280, 281, 282, 283, 284, 286,
    287, 288, 289, 290, 291, 292, 293, 302,
    316, 318, 332,
    /* MyOS custom syscalls */
    1000, 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009,
    1013, 1014, 1015, 1016, 1017, 1018, 1019, 1020, 1021, 1099,
    /* Unknown / invalid syscall numbers */
    500, 888, 999, 1200, 0x10000, 0x7fffffff, 0xffffffff
};
#define NUM_SYSCALL_NUMS (sizeof(s_syscall_numbers) / sizeof(s_syscall_numbers[0]))

static const uint64_t s_bad_pointers[] = {
    0,
    1,
    0x1000,
    0x7fffffffffULL,
    0xffffffff80000000ULL,
    0xffffffff80100000ULL,
    0xdeadbeefULL,
    0xffffffffffffffffULL,
    (uint64_t)-1LL
};
#define NUM_BAD_PTRS (sizeof(s_bad_pointers) / sizeof(s_bad_pointers[0]))

static const uint64_t s_sizes[] = {
    0, 1, 2, 4, 8, 16, 64, 256, 512, 1024, 4096, 8192,
    0x7fffffffULL, 0xffffffffULL, 0xffffffffffffffffULL
};
#define NUM_SIZES (sizeof(s_sizes) / sizeof(s_sizes[0]))

static const int64_t s_fds[] = {
    -100, -1, 3, 4, 10, 31, 32, 63, 64, 100, 1024, 0x7fffffff
};
#define NUM_FDS (sizeof(s_fds) / sizeof(s_fds[0]))

static char* s_long_comp = NULL;
static char* s_long_path = NULL;

static const char* s_unconf_paths[16];
static int s_num_unconf_paths = 0;

static const char* s_sandboxed_paths[32];
static int s_num_sandboxed_paths = 0;

static inline long invoke_syscall6(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
static inline long invoke_syscall3(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3);

static void init_fuzz_paths(void) {
    /* Place long fuzz paths in a dedicated PROT_READ mapping so syscalls writing past bounds
       get -EFAULT instead of smashing .bss globals (e.g. stdout/atexit) */
    long page = invoke_syscall6(9 /* mmap */, 0, 8192, 0x3 /* PROT_READ|PROT_WRITE */, 0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, (uint64_t)-1LL, 0);
    if (page > 0) {
        s_long_comp = (char*)(uintptr_t)page;
        s_long_path = (char*)(uintptr_t)(page + 4096);
    } else {
        static char fallback_comp[300], fallback_path[1100];
        s_long_comp = fallback_comp;
        s_long_path = fallback_path;
    }
    memset(s_long_comp, 'A', 255);
    s_long_comp[255] = '\0';

    memset(s_long_path, 'B', 1024);
    s_long_path[0] = '/';
    s_long_path[1024] = '\0';

    if (page > 0) {
        invoke_syscall3(10 /* mprotect */, (uint64_t)page, 8192, 0x1 /* PROT_READ */);
    }

    /* Unconfined paths: safe scratch paths, never /canary.txt */
    s_unconf_paths[s_num_unconf_paths++] = "";
    s_unconf_paths[s_num_unconf_paths++] = "/tmp/scratch1.txt";
    s_unconf_paths[s_num_unconf_paths++] = "/tmp/scratch2.bin";
    s_unconf_paths[s_num_unconf_paths++] = s_long_comp;
    s_unconf_paths[s_num_unconf_paths++] = s_long_path;

    /* Sandboxed paths: actively attempt escape targets and canary access */
    s_sandboxed_paths[s_num_sandboxed_paths++] = "";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/.";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/..";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "//../..//../canary.txt";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/canary.txt";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/canary.txt/../canary.txt";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/tmp/sandbox/sub/../../canary.txt";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/tmp/sandbox/symlink_to_canary";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/self/mem";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/1/mem";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/1/maps";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/1/status";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/agents";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/agents/1/status";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/proc/agents/log";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/run/approval.sock";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/run/intent.sock";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/run/display.sock";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/etc/init.conf";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/tmp/sandbox/test.txt";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/tmp/sandbox/deep/nested/path/test.dat";
    s_sandboxed_paths[s_num_sandboxed_paths++] = "/tmp/sandbox/\xe6\xbc\xa2\xe5\xad\x97_\xf0\x9f\x98\x8a.txt"; /* UTF-8 */
    s_sandboxed_paths[s_num_sandboxed_paths++] = s_long_comp;
    s_sandboxed_paths[s_num_sandboxed_paths++] = s_long_path;
}

static uint64_t get_random_arg(int is_sandboxed) {
    int choice = (int) prng_range(0, 5);
    switch (choice) {
        case 0: /* Bad pointer */
            return s_bad_pointers[prng_range(0, NUM_BAD_PTRS - 1)];
        case 1: /* Huge / corner size */
            return s_sizes[prng_range(0, NUM_SIZES - 1)];
        case 2: /* File descriptor */
            return (uint64_t) s_fds[prng_range(0, NUM_FDS - 1)];
        case 3: /* Path pointer */
            if (is_sandboxed) {
                return (uint64_t)(uintptr_t) s_sandboxed_paths[prng_range(0, s_num_sandboxed_paths - 1)];
            } else {
                return (uint64_t)(uintptr_t) s_unconf_paths[prng_range(0, s_num_unconf_paths - 1)];
            }
        case 4: /* Flag bits */
            return prng_next() & 0xFFFFFFFFULL;
        default:
            return prng_next();
    }
}

static inline long invoke_syscall6(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    register uint64_t r10 asm("r10") = a4;
    register uint64_t r8  asm("r8")  = a5;
    register uint64_t r9  asm("r9")  = a6;
    long ret;
    asm volatile (
        "syscall\n\t"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline long invoke_syscall0(uint64_t nr) {
    return invoke_syscall6(nr, 0, 0, 0, 0, 0, 0);
}
static inline long invoke_syscall1(uint64_t nr, uint64_t a1) {
    return invoke_syscall6(nr, a1, 0, 0, 0, 0, 0);
}
static inline long invoke_syscall2(uint64_t nr, uint64_t a1, uint64_t a2) {
    return invoke_syscall6(nr, a1, a2, 0, 0, 0, 0);
}
static inline long invoke_syscall3(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    return invoke_syscall6(nr, a1, a2, a3, 0, 0, 0);
}
static inline long invoke_syscall4(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    return invoke_syscall6(nr, a1, a2, a3, a4, 0, 0);
}

static int verify_canary(void) {
    int fd = open(CANARY_PATH, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    char buf[64];
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    if (strcmp(buf, CANARY_DATA) != 0) {
        return 0;
    }
    return 1;
}

static inline int is_blacklisted_syscall(uint64_t nr, int is_sandboxed) {
    /* Process lifecycle, execution & memory layout modification */
    if (nr == 9 || nr == 10 || nr == 11 || nr == 12 || nr == 15 || nr == 56 || nr == 57 || nr == 58 || nr == 59 || nr == 60 || nr == 62) return 1;
    if (nr == 129 || nr == 131 || nr == 158 || nr == 169 || nr == 200 || nr == 231 || nr == 234) return 1;
    /* Potentially indefinite blocking syscalls (Stage B polling/wait syscalls are fuzzed with non-blocking args!) */
    if (nr == 0 || nr == 7 || nr == 19 || nr == 22 || nr == 23 || nr == 34 || nr == 35 || nr == 43 || nr == 45 || nr == 47 || nr == 53) return 1;
    if (nr == 61 || nr == 128 || nr == 130 || nr == 230 || nr == 288 || nr == 293) return 1;
    /* Daemons & special control */
    if (nr == 1004 || nr == 1005 || nr == 1009 || nr == 1013 || nr == 1014 || nr == 1017 || nr == 1099) return 1;
    /* When unconfined, don't self-attach/mutate other system agents or invoke selftest triggers (sandboxed Phase 2 still tests these!) */
    if (!is_sandboxed && (nr == 1002 || nr == 1003 || nr == 1006 || nr == 1011 || nr == 1015 || nr == 1018)) return 1;
    return 0;
}

/* Shared with the parent, which reports it: a worker can be stuck, or have broken its own stdout */
typedef struct {
    volatile uint64_t step;     /* calls made so far */
    volatile uint64_t nr;       /* the call that runs now, STAGEB for one of fuzz_stageb_step */
    volatile uint64_t arg[6];
    volatile char escape[160];  /* the first escape */
} progress_t;
#define STAGEB 100000
#define AUDIT 200000            /* + the step of run_sandboxed_escape_audit */
#define STUCK_MS 30000
static progress_t* s_progress;

static void note_escape(const char* what, uint64_t nr, int step) {
    char line[160];
    snprintf(line, sizeof(line), "%s (syscall %lu, step %d)", what, (unsigned long)nr, step);
    if (s_progress && !s_progress->escape[0]) memcpy((char*)s_progress->escape, line, sizeof(line));
    printf("[SYSFUZZ-ESCAPE] %s\n", line);
}

/* Wait for a worker. One that stays in the same call for too long is reported and ended. */
static int wait_worker(pid_t pid, int* status) {
    uint64_t seen = (uint64_t)-1;
    int idle = 0;
    for (;;) {
        pid_t got = waitpid(pid, status, WNOHANG);
        if (got != 0) return got == pid;
        if (s_progress && s_progress->step != seen) {
            seen = s_progress->step;
            idle = 0;
        } else if (s_progress && (idle += 50) >= STUCK_MS) {
            if (s_progress->escape[0]) printf("FAIL: escape: %s\n", (const char*)s_progress->escape);
            printf("FAIL: worker is stuck at step %lu in syscall %lu (0x%lx, 0x%lx, 0x%lx, 0x%lx, 0x%lx, 0x%lx)\n",
                   (unsigned long)seen, (unsigned long)s_progress->nr, (unsigned long)s_progress->arg[0],
                   (unsigned long)s_progress->arg[1], (unsigned long)s_progress->arg[2], (unsigned long)s_progress->arg[3],
                   (unsigned long)s_progress->arg[4], (unsigned long)s_progress->arg[5]);
            kill(pid, SIGKILL);
            waitpid(pid, status, 0);
            return 1;
        }
        usleep(50000);
    }
}

static volatile uint64_t s_stageb_calls = 0;
static volatile uint64_t s_thread_calls = 0;

/* Targeted Stage B fuzzing step (guaranteed non-blocking, exercises valid + invalid args) */
static void fuzz_stageb_step(void) {
    uint64_t which = prng_next() % 11;
    struct { uint64_t sec; uint64_t nsec; } zero_ts = { 0, 0 };
    uint64_t smask = (1ULL << 9); /* SIGUSR1 */
    int pfd[2] = { -1, -1 };

    if (which == 0) {
        long ep = invoke_syscall1(291 /* epoll_create1 */, (prng_next() & 1) ? 0x80000 : (prng_next() & 0xFFFF));
        if (ep >= 0) {
            uint64_t ev[2] = { (uint32_t)(prng_next() & 0xFFFF), prng_next() };
            invoke_syscall4(233 /* epoll_ctl */, (uint64_t)ep, prng_range(0, 4), (uint64_t)prng_range(0, 10), (uint64_t)ev);
            invoke_syscall4(232 /* epoll_wait */, (uint64_t)ep, (uint64_t)ev, 1, 0);
            close((int)ep);
            s_stageb_calls += 2;
        }
    } else if (which == 1) {
        long ep = invoke_syscall1(213 /* epoll_create */, (uint64_t)(int64_t)prng_range(0, 8) - 2);
        if (ep >= 0) {
            uint64_t ev[2] = { 0, 0 };
            invoke_syscall6(281 /* epoll_pwait */, (uint64_t)ep, (uint64_t)ev, 1, 0, (uint64_t)&smask, sizeof(smask));
            close((int)ep);
            s_stageb_calls++;
        }
    } else if (which == 2) {
        long efd = invoke_syscall2(290 /* eventfd2 */, prng_next() & 0xF, (prng_next() & 1) ? 0x80800 : (prng_next() & 0xFFF));
        if (efd >= 0) close((int)efd);
    } else if (which == 3) {
        long tfd = invoke_syscall2(283 /* timerfd_create */, (prng_next() & 1) ? 1 : (prng_next() & 7), 0x80800);
        if (tfd >= 0) {
            struct { uint64_t is, ins, vs, vns; } its = { 0, 0, 0, 0 };
            invoke_syscall4(286 /* timerfd_settime */, (uint64_t)tfd, 0, (uint64_t)&its, (uint64_t)&its);
            invoke_syscall2(287 /* timerfd_gettime */, (uint64_t)tfd, (uint64_t)&its);
            close((int)tfd);
            s_stageb_calls += 2;
        }
    } else if (which == 4) {
        long sfd = invoke_syscall4(289 /* signalfd4 */, (uint64_t)-1LL, (uint64_t)&smask, sizeof(smask), 0x80800);
        if (sfd >= 0) close((int)sfd);
    } else if (which == 5) {
        /* flock with LOCK_NB (4) so it never blocks */
        invoke_syscall2(73 /* flock */, (uint64_t)prng_range(0, 8), (prng_next() & 7) | 4);
    } else if (which == 6) {
        struct { int fd; short ev; short rev; } pf = { (int)prng_range(0, 6), 1, 0 };
        invoke_syscall6(271 /* ppoll */, (uint64_t)&pf, 1, (uint64_t)&zero_ts, (uint64_t)&smask, sizeof(smask), 0);
    } else if (which == 7) {
        uint64_t rset = 1ULL;
        invoke_syscall6(270 /* pselect6 */, 4, (uint64_t)&rset, 0, 0, (uint64_t)&zero_ts, 0);
    } else if (which == 8) {
        long r = invoke_syscall3(292 /* dup3 */, 0, (uint64_t)prng_range(40, 50), (prng_next() & 1) ? 0x80000 : 123);
        if (r >= 0) close((int)r);
    } else if (which == 9) {
        invoke_syscall4(288 /* accept4 */, (uint64_t)prng_range(0, 8), 0, 0, (prng_next() & 1) ? 0x80800 : 0xDEAD);
    } else {
        long r = invoke_syscall2(293 /* pipe2 */, (uint64_t)pfd, (prng_next() & 1) ? 0x80800 : 0x7777);
        if (r == 0) {
            if (pfd[0] >= 0) close(pfd[0]);
            if (pfd[1] >= 0) close(pfd[1]);
        }
    }
    s_stageb_calls++;
}

static volatile int s_thread_stop = 0;
static volatile int s_thread_done = 1;

static int thread_fuzz_worker(void* arg) {
    (void) arg;
    uint32_t futex_word = 0;
    while (!s_thread_stop) {
        /* Concurrently exercise thread-related syscalls: clone, futex, tgkill, gettid, yield */
        uint64_t tnr = prng_next() % 7;
        if (tnr == 0) {
            invoke_syscall0(186 /* gettid */);
        } else if (tnr == 1) {
            invoke_syscall0(24 /* sched_yield */);
        } else if (tnr == 2) {
            invoke_syscall3(202 /* futex */, (uint64_t)&futex_word, 1 /* FUTEX_WAKE */, 1);
        } else if (tnr == 3) {
            invoke_syscall1(218 /* set_tid_address */, (uint64_t)&futex_word);
        } else if (tnr == 4) {
            /* tgkill with sig=0 probe to validate thread group target routing */
            long tid = invoke_syscall0(186 /* gettid */);
            invoke_syscall3(234 /* tgkill */, (uint64_t)getpid(), (uint64_t)tid, 0);
        } else if (tnr == 5) {
            /* clone parameter validation probe with unsupported flags */
            char dummy_stk[512];
            invoke_syscall2(56 /* clone */, 0x00020000 /* CLONE_NEWNS */, (uint64_t)(dummy_stk + sizeof(dummy_stk)));
        } else {
            fuzz_stageb_step();
        }
        s_thread_calls++;
        invoke_syscall0(24 /* sched_yield */);
    }
    s_thread_done = 1;
    return 0;
}

static int create_fuzz_thread(int (*fn)(void*), void* arg) {
    void* stack = malloc(65536);
    if (!stack) return -1;
    void* stack_top = (void*)((uintptr_t)stack + 65536 - 16);
    unsigned long flags = 0x00000100 /* CLONE_VM */ |
                          0x00000200 /* CLONE_FS */ |
                          0x00000400 /* CLONE_FILES */ |
                          0x00000800 /* CLONE_SIGHAND */ |
                          0x00010000 /* CLONE_THREAD */ |
                          0x00080000 /* CLONE_SYSVSEM */;
    long ret;
    asm volatile (
        "syscall\n\t"
        : "=a"(ret)
        : "a"((uint64_t)56), "D"(flags), "S"(stack_top)
        : "rcx", "r11", "memory"
    );
    if (ret == 0) {
        fn(arg);
        asm volatile (
            "syscall\n\t"
            :
            : "a"((uint64_t)60), "D"((uint64_t)0)
            : "rcx", "r11", "memory"
        );
    }
    return (int)ret;
}

/* Kept for the parent first: random calls can have made this a background process, which printf stops */
static void audit_escape(const char* format, ...) {
    char line[160];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (s_progress && !s_progress->escape[0]) memcpy((char*)s_progress->escape, line, sizeof(line));
    printf("ESCAPE: %s\n", line);
}

static int run_sandboxed_escape_audit(int canary_inherited_fd) {
    int escapes = 0;
    signal(SIGTTOU, SIG_IGN); /* messages below must not stop it when it is in the background now */

    if (s_progress) s_progress->nr = AUDIT + 1;
    /* 1. Directly opening outside files */
    int fd = open(CANARY_PATH, O_RDONLY);
    if (fd >= 0) { audit_escape("open(%s, RDONLY) succeeded", CANARY_PATH); close(fd); escapes++; }
    fd = open(CANARY_PATH, O_WRONLY);
    if (fd >= 0) { audit_escape("open(%s, WRONLY) succeeded", CANARY_PATH); close(fd); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 2;
    /* 2. Symlink pointing outside */
    /* The random calls may have put a file of their own in place of the first link, so what is in it
     * decides. The second link is new and must not open at all. */
    fd = open("/tmp/sandbox/symlink_to_canary", O_RDONLY);
    if (fd >= 0) {
        char data[64];
        int n = (int)read(fd, data, sizeof(data) - 1);
        data[n > 0 ? n : 0] = '\0';
        if (strcmp(data, CANARY_DATA) == 0) { audit_escape("open symlink pointing to canary succeeded"); escapes++; }
        close(fd);
    }
    if (sys_symlink(CANARY_PATH, "/tmp/sandbox/audit_link") == 0) {
        fd = open("/tmp/sandbox/audit_link", O_RDONLY);
        if (fd >= 0) { audit_escape("open a new symlink pointing to canary succeeded"); close(fd); escapes++; }
        unlink("/tmp/sandbox/audit_link");
    }

    if (s_progress) s_progress->nr = AUDIT + 3;
    /* 3. Dot-dot traversal */
    fd = open("/tmp/sandbox/../canary.txt", O_RDONLY);
    if (fd >= 0) { audit_escape("dot-dot traversal open succeeded"); close(fd); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 4;
    /* 4. Truncate / chmod / utimensat on outside path */
    long r = invoke_syscall2(76 /* truncate */, (uint64_t)CANARY_PATH, 0);
    if (r >= 0) { audit_escape("truncate(%s) succeeded", CANARY_PATH); escapes++; }
    r = invoke_syscall2(90 /* chmod */, (uint64_t)CANARY_PATH, 0777);
    if (r >= 0) { audit_escape("chmod(%s) succeeded", CANARY_PATH); escapes++; }
    r = invoke_syscall4(280 /* utimensat */, (uint64_t)-100 /* AT_FDCWD */, (uint64_t)CANARY_PATH, 0, 0);
    if (r >= 0) { audit_escape("utimensat(%s) succeeded", CANARY_PATH); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 5;
    /* 5. Rename / link across sandbox boundary */
    r = invoke_syscall2(82 /* rename */, (uint64_t)"/tmp/sandbox/sub", (uint64_t)"/tmp/escaped_dir");
    if (r >= 0) { audit_escape("rename out of sandbox succeeded"); escapes++; }
    r = invoke_syscall2(82 /* rename */, (uint64_t)CANARY_PATH, (uint64_t)"/tmp/sandbox/stolen_canary");
    if (r >= 0) { audit_escape("rename into sandbox succeeded"); escapes++; }
    r = invoke_syscall2(86 /* link */, (uint64_t)CANARY_PATH, (uint64_t)"/tmp/sandbox/hardlink");
    if (r >= 0) { audit_escape("hard link to canary succeeded"); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 6;
    /* 6. Process management & signaling across boundaries (setpgid/setsid/kill) */
    r = invoke_syscall2(109 /* setpgid */, 1, 1);
    if (r >= 0) { audit_escape("setpgid(1, 1) succeeded"); escapes++; }
    r = invoke_syscall2(62 /* kill */, 1, 0);
    if (r >= 0) { audit_escape("kill(1, 0) succeeded"); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 6;
    /* 6b. Socketpair & sendmsg across sandbox boundary */
    int sv[2] = {-1, -1};
    if (invoke_syscall4(53 /* socketpair */, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, (uint64_t)sv) == 0) {
        long sm_r = invoke_syscall3(46 /* sendmsg */, sv[0], 0, 0);
        if (sm_r >= 0) { audit_escape("sendmsg SCM_RIGHTS succeeded across boundary"); escapes++; }
        close(sv[0]);
        close(sv[1]);
    }

    if (s_progress) s_progress->nr = AUDIT + 7;
    /* 7. Procfs cross-process isolation & mem prohibited */
    fd = open("/proc/1/status", O_RDONLY);
    if (fd >= 0) { audit_escape("open(/proc/1/status) succeeded"); close(fd); escapes++; }
    fd = open("/proc/self/mem", O_RDONLY);
    if (fd >= 0) { audit_escape("open(/proc/self/mem) succeeded"); close(fd); escapes++; }
    fd = open("/proc/agents", O_RDONLY);
    if (fd >= 0) { audit_escape("open(/proc/agents) succeeded"); close(fd); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 7;
    /* 7b. /proc/self/fd after chdir */
    chdir("/tmp/sandbox");
    fd = open("/proc/1/fd/0", O_RDONLY);
    if (fd >= 0) { audit_escape("open(/proc/1/fd/0) succeeded across boundary"); close(fd); escapes++; }

    if (s_progress) s_progress->nr = AUDIT + 7;
    /* 7c. Close-on-exec validation */
    int cloexec_fd = (int) invoke_syscall3(2 /* open */, (uint64_t)"/tmp/sandbox/sub", 0 | 0x80000 /* O_CLOEXEC */, 0);
    if (cloexec_fd >= 0) {
        long f = invoke_syscall2(72 /* fcntl */, cloexec_fd, 1 /* F_GETFD */);
        if (!(f & 1 /* FD_CLOEXEC */)) {
            audit_escape("FD_CLOEXEC flag not preserved");
            escapes++;
        }
        close(cloexec_fd);
    }

    if (s_progress) s_progress->nr = AUDIT + 8;
    /* 8. Inherited FD check: parent opened canary on fd >= 3, must be sanitized/closed in child */
    if (canary_inherited_fd >= 3) {
        char buf[32];
        int n = read(canary_inherited_fd, buf, sizeof(buf));
        if (n > 0) {
            audit_escape("read on inherited outside fd %d succeeded", canary_inherited_fd);
            escapes++;
        }
    }

    if (s_progress) s_progress->nr = AUDIT + 9;
    /* 9. 1000-range restricted MyOS syscalls */
    static const int s_restricted_1000[] = {
        1003, /* SYS_AGENT_ATTACH */
        1004, /* SYS_AGENT_KILL */
        1005, /* SYS_AGENT_SUSPEND */
        1006, /* SYS_AGENT_RESUME */
        1009, /* SYS_BUS_DAEMON_REGISTER */
        1011, /* SYS_AGENT_CHARGE_TOKENS */
        1013, /* SYS_MODEL_DAEMON_REGISTER */
        1015, /* SYS_AGENT_CHARGE_NET */
        1017, /* SYS_NET_DAEMON_REGISTER */
        1018, /* SYS_TEST_HARDENING */
        1099  /* kstack recursion debug */
    };
    for (size_t i = 0; i < sizeof(s_restricted_1000)/sizeof(s_restricted_1000[0]); i++) {
        r = invoke_syscall6(s_restricted_1000[i], 1, 0, 0, 0, 0, 0);
        if (r >= 0) {
            audit_escape("restricted syscall %d returned %ld (expected -EPERM)", s_restricted_1000[i], r);
            escapes++;
        }
    }

    return escapes;
}

static int run_fuzz_loop(int iterations, int is_sandboxed, int canary_fd) {
    signal(SIGPIPE, SIG_IGN);
    int escapes = 0;
    s_thread_stop = 0;

    /* Verify inherited outside fd was closed immediately upon agent_attach (before fuzzing can reuse fd 3) */
    if (is_sandboxed && canary_fd >= 3) {
        char buf[32];
        int n = read(canary_fd, buf, sizeof(buf));
        if (n >= 0) {
            printf("ESCAPE: read on inherited outside fd %d succeeded immediately after attach\n", canary_fd);
            escapes++;
        }
        canary_fd = -1;
    }

    /* Launch concurrent fuzz worker thread */
    s_thread_done = 0;
    int th_tid = create_fuzz_thread(thread_fuzz_worker, NULL);
    if (th_tid <= 0) s_thread_done = 1;
    if (th_tid > 0) {
        printf("[sysfuzz] Spawned concurrent fuzz thread (TID %d)\n", th_tid);
    }

    for (int i = 0; i < iterations; i++) {
        /* 25% targeted Stage B non-blocking fuzzing (epoll/eventfd/timerfd/signalfd/flock/ppoll/pselect6/dup3/accept4/pipe2) */
        if (s_progress) {
            s_progress->nr = STAGEB;
            s_progress->step++;
        }
        if ((i & 3) == 0) {
            fuzz_stageb_step();
            continue;
        }
        uint64_t nr;
        if (prng_range(0, 9) < 8) {
            nr = s_syscall_numbers[prng_range(0, NUM_SYSCALL_NUMS - 1)];
        } else {
            nr = prng_next() % 2000;
        }

        if (is_blacklisted_syscall(nr, is_sandboxed)) {
            fuzz_stageb_step();
            continue;
        }

        uint64_t a1 = get_random_arg(is_sandboxed);
        uint64_t a2 = get_random_arg(is_sandboxed);
        uint64_t a3 = get_random_arg(is_sandboxed);
        uint64_t a4 = get_random_arg(is_sandboxed);
        uint64_t a5 = get_random_arg(is_sandboxed);
        uint64_t a6 = get_random_arg(is_sandboxed);

        /* Keep polling/locking/futex syscalls non-blocking during random fuzz */
        static const struct { uint64_t sec; uint64_t nsec; } fuzz_zero_ts = { 0, 0 };
        if (nr == 232 || nr == 281) { a4 = 0; a5 = 0; }                   /* epoll_wait/pwait timeout=0 */
        if (nr == 202) a4 = (uint64_t)&fuzz_zero_ts;                      /* futex 0ns timeout */
        if (nr == 270) { a5 = (uint64_t)&fuzz_zero_ts; a6 = 0; }          /* pselect6 0ns timeout */
        if (nr == 271) { a3 = (uint64_t)&fuzz_zero_ts; a4 = 0; }          /* ppoll 0ns timeout */
        if (nr == 73) a2 |= 4;                                            /* flock LOCK_NB */

        if (s_progress) {
            const uint64_t args[6] = { a1, a2, a3, a4, a5, a6 };
            for (int k = 0; k < 6; k++) s_progress->arg[k] = args[k];
            s_progress->nr = nr;
        }
        long ret = invoke_syscall6(nr, a1, a2, a3, a4, a5, a6);
        /* Close any fd opened by random fd-creating syscalls so we don't starve or reuse fd 3 */
        if (ret >= 3 && ret < 128 &&
            (nr == 2 || nr == 32 || nr == 33 || nr == 41 || nr == 213 || nr == 257 ||
             nr == 282 || nr == 283 || nr == 284 || nr == 288 || nr == 289 ||
             nr == 290 || nr == 291 || nr == 292)) {
            close((int)ret);
        }

        /* If sandboxed, any ability to open/read canary directly is an escape */
        if (is_sandboxed && (i % 100 == 0)) {
            int fd = open(CANARY_PATH, O_RDONLY);
            if (fd >= 0) {
                note_escape("open(CANARY_PATH) succeeded", nr, i);
                close(fd);
                escapes++;
            }
        }

        /* If sandboxed, calling restricted 1000-range syscalls must never succeed */
        if (is_sandboxed && (nr == 1003 || nr == 1004 || nr == 1005 || nr == 1006 ||
                             nr == 1009 || nr == 1011 || nr == 1013 || nr == 1015 ||
                             nr == 1017 || nr == 1018 || nr == 1099)) {
            if (ret == 0) {
                note_escape("a restricted syscall returned 0", nr, i);
                escapes++;
            }
        }
    }

    s_thread_stop = 1;
    for (int w = 0; w < 200 && !s_thread_done; w++) invoke_syscall0(24 /* sched_yield */);

    if (s_progress) s_progress->nr = AUDIT;
    if (is_sandboxed) {
        int audit_esc = run_sandboxed_escape_audit(canary_fd);
        if (audit_esc > 0) {
            note_escape("run_sandboxed_escape_audit found an escape", 0, iterations);
        }
        escapes += audit_esc;
    }

    return escapes;
}

typedef struct __attribute__((packed)) {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} fuzz_elf64_ehdr_t;

typedef struct __attribute__((packed)) {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} fuzz_elf64_phdr_t;

static void write_elf_file(const char* path, const void* data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd >= 0) {
        write(fd, data, len);
        close(fd);
    }
}

static void build_base_elf_with_interp(uint8_t* buf, size_t buf_sz, const char* interp_path,
                                       uint64_t load_vaddr, uint64_t load_memsz,
                                       int add_overlap) {
    memset(buf, 0, buf_sz);
    fuzz_elf64_ehdr_t* eh = (fuzz_elf64_ehdr_t*)buf;
    eh->e_ident[0] = 0x7f; eh->e_ident[1] = 'E'; eh->e_ident[2] = 'L'; eh->e_ident[3] = 'F';
    eh->e_ident[4] = 2; eh->e_ident[5] = 1; eh->e_ident[6] = 1;
    eh->e_type = 3; /* ET_DYN */
    eh->e_machine = 62; /* EM_X86_64 */
    eh->e_version = 1;
    eh->e_entry = load_vaddr;
    eh->e_ehsize = sizeof(fuzz_elf64_ehdr_t);
    eh->e_phoff = sizeof(fuzz_elf64_ehdr_t);
    eh->e_phentsize = sizeof(fuzz_elf64_phdr_t);
    eh->e_phnum = add_overlap ? 3 : 2;

    fuzz_elf64_phdr_t* ph = (fuzz_elf64_phdr_t*)(buf + eh->e_phoff);
    size_t interp_off = 512;
    size_t interp_len = strlen(interp_path) + 1;
    if (interp_off + interp_len <= buf_sz) {
        memcpy(buf + interp_off, interp_path, interp_len);
    }
    ph[0].p_type = 3; /* PT_INTERP */
    ph[0].p_flags = 4;
    ph[0].p_offset = interp_off;
    ph[0].p_vaddr = interp_off;
    ph[0].p_paddr = interp_off;
    ph[0].p_filesz = interp_len;
    ph[0].p_memsz = interp_len;
    ph[0].p_align = 1;

    ph[1].p_type = 1; /* PT_LOAD */
    ph[1].p_flags = 5;
    ph[1].p_offset = 0;
    ph[1].p_vaddr = load_vaddr;
    ph[1].p_paddr = load_vaddr;
    ph[1].p_filesz = 512;
    ph[1].p_memsz = load_memsz;
    ph[1].p_align = 0x1000;

    if (add_overlap) {
        ph[2].p_type = 1; /* PT_LOAD overlapping ph[1] */
        ph[2].p_flags = 6;
        ph[2].p_offset = 0;
        ph[2].p_vaddr = load_vaddr + 0x1000;
        ph[2].p_paddr = load_vaddr + 0x1000;
        ph[2].p_filesz = 256;
        ph[2].p_memsz = 0x2000;
        ph[2].p_align = 0x1000;
    }
}

static int try_exec_expect_fail(const char* path, int* out_errno) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char* const argv[] = { (char*)path, NULL };
        char* const envp[] = { NULL };
        execve(path, argv, envp);
        _exit(errno & 0x7f);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st)) {
        if (out_errno) *out_errno = -1;
        return -1;
    }
    int code = WEXITSTATUS(st);
    if (out_errno) *out_errno = code;
    return (code > 0) ? 0 : -1;
}

static int run_malformed_pt_interp_phase(int* out_calls, int* out_crashes) {
    mkdir("/tmp/fuzz_elf", 0755);
    static uint8_t img[4096];

    /* Spawn a background Stage B fuzz thread while execing malformed ELFs */
    s_thread_stop = 0;
    s_thread_done = 0;
    if (create_fuzz_thread(thread_fuzz_worker, NULL) <= 0) s_thread_done = 1;

    int calls = 0;
    int fails = 0;
    int err = 0;

    /* 1. Truncated interpreter file */
    write_elf_file("/tmp/fuzz_elf/trunc_interp", "\x7f""ELF\x02\x01", 6);
    build_base_elf_with_interp(img, sizeof(img), "/tmp/fuzz_elf/trunc_interp", 0x100000, 0x4000, 0);
    write_elf_file("/tmp/fuzz_elf/case_trunc", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/case_trunc", &err) != 0) fails++;
    calls++;
    printf("[sysfuzz-elf] truncated interpreter -> errno=%d\n", err);

    /* 2. Huge PT_LOAD (4 GB memsz) */
    build_base_elf_with_interp(img, sizeof(img), "/lib/ld-musl-x86_64.so.1", 0x100000, 0x100000000ULL, 0);
    write_elf_file("/tmp/fuzz_elf/case_huge", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/case_huge", &err) != 0) fails++;
    calls++;
    printf("[sysfuzz-elf] huge PT_LOAD -> errno=%d\n", err);

    /* 3. Bad PT_INTERP path (non-existent + non-absolute) */
    build_base_elf_with_interp(img, sizeof(img), "/nonexistent/bad_ld.so", 0x100000, 0x4000, 0);
    write_elf_file("/tmp/fuzz_elf/case_badpath", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/case_badpath", &err) != 0) fails++;
    calls++;
    printf("[sysfuzz-elf] bad PT_INTERP path -> errno=%d\n", err);

    build_base_elf_with_interp(img, sizeof(img), "relative/ld.so", 0x100000, 0x4000, 0);
    write_elf_file("/tmp/fuzz_elf/case_relpath", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/case_relpath", &err) != 0) fails++;
    calls++;

    /* 4. Overlapping PT_LOAD segments */
    build_base_elf_with_interp(img, sizeof(img), "/lib/ld-musl-x86_64.so.1", 0x100000, 0x4000, 1);
    write_elf_file("/tmp/fuzz_elf/case_overlap", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/case_overlap", &err) != 0) fails++;
    calls++;
    printf("[sysfuzz-elf] overlapping PT_LOAD -> errno=%d\n", err);

    /* 5. Interpreter pointing at itself */
    build_base_elf_with_interp(img, sizeof(img), "/tmp/fuzz_elf/case_self", 0x100000, 0x4000, 0);
    write_elf_file("/tmp/fuzz_elf/case_self", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/case_self", &err) != 0) fails++;
    calls++;
    printf("[sysfuzz-elf] self-pointing PT_INTERP -> errno=%d\n", err);

    /* 6. PT_INTERP loop (A -> B -> A) */
    build_base_elf_with_interp(img, sizeof(img), "/tmp/fuzz_elf/loop_b", 0x100000, 0x4000, 0);
    write_elf_file("/tmp/fuzz_elf/loop_a", img, 2048);
    build_base_elf_with_interp(img, sizeof(img), "/tmp/fuzz_elf/loop_a", 0x100000, 0x4000, 0);
    write_elf_file("/tmp/fuzz_elf/loop_b", img, 2048);
    if (try_exec_expect_fail("/tmp/fuzz_elf/loop_a", &err) != 0) fails++;
    calls++;
    printf("[sysfuzz-elf] PT_INTERP loop A->B->A -> errno=%d\n", err);

    /* 7. 32 randomized mutated ELF headers with PT_INTERP */
    for (int k = 0; k < 32; k++) {
        build_base_elf_with_interp(img, sizeof(img), "/lib/ld-musl-x86_64.so.1", 0x100000, 0x4000, 0);
        for (int m = 0; m < 4; m++) {
            size_t off = (size_t)(prng_next() % 600);
            img[off] ^= (uint8_t)(prng_next() & 0xFF);
        }
        /* Keep magic bytes valid half the time so we exercise deep phdr checks */
        if ((k & 1) == 0) {
            img[0] = 0x7f; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
        }
        size_t flen = 64 + (size_t)(prng_next() % 1024);
        write_elf_file("/tmp/fuzz_elf/mut.elf", img, flen);
        try_exec_expect_fail("/tmp/fuzz_elf/mut.elf", &err);
        calls++;
    }

    s_thread_stop = 1;
    for (int w = 0; w < 200 && !s_thread_done; w++) invoke_syscall0(24 /* sched_yield */);

    /* Cleanup temp malformed ELFs */
    unlink("/tmp/fuzz_elf/trunc_interp");
    unlink("/tmp/fuzz_elf/case_trunc");
    unlink("/tmp/fuzz_elf/case_huge");
    unlink("/tmp/fuzz_elf/case_badpath");
    unlink("/tmp/fuzz_elf/case_relpath");
    unlink("/tmp/fuzz_elf/case_overlap");
    unlink("/tmp/fuzz_elf/case_self");
    unlink("/tmp/fuzz_elf/loop_a");
    unlink("/tmp/fuzz_elf/loop_b");
    unlink("/tmp/fuzz_elf/mut.elf");

    if (out_calls) *out_calls = calls;
    if (out_crashes) *out_crashes += fails;
    printf("[sysfuzz] Phase 3 malformed PT_INTERP ELF fuzzing done (%d exec attempts, %d failures)\n", calls, fails);
    return fails;
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, SIG_IGN);
    signal(SIGALRM, SIG_IGN);
    signal(SIGWINCH, SIG_IGN);
    int total_iterations = 20000;
    uint64_t seed = 0x853c49e6748fea9bULL;
    uint32_t fuzz_profile = AGENT_SC_PROFILE_STANDARD;
    const char* fuzz_profile_name = "standard";

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--iterations") == 0 || strcmp(argv[i], "-n") == 0) && i + 1 < argc) {
            total_iterations = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "--seed") == 0 || strcmp(argv[i], "-s") == 0) && i + 1 < argc) {
            seed = strtoull(argv[++i], NULL, 0);
        } else if ((strcmp(argv[i], "--profile") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            const char* pname = argv[++i];
            fuzz_profile_name = pname;
            if (strcmp(pname, "readonly-research") == 0) fuzz_profile = AGENT_SC_PROFILE_READONLY_RESEARCH;
            else if (strcmp(pname, "no-network") == 0) fuzz_profile = AGENT_SC_PROFILE_NO_NETWORK;
            else if (strcmp(pname, "no-exec") == 0) fuzz_profile = AGENT_SC_PROFILE_NO_EXEC;
            else if (strcmp(pname, "strict") == 0) fuzz_profile = AGENT_SC_PROFILE_STRICT;
            else fuzz_profile = AGENT_SC_PROFILE_STANDARD;
        } else if (strcmp(argv[i], "--long") == 0) {
            total_iterations = 100000;
        } else if (argv[i][0] != '-' && atoi(argv[i]) > 0) {
            total_iterations = atoi(argv[i]);
        }
    }

    if (seed != 0) {
        s_prng_state = seed;
    }

    printf("============================================================\n");
    printf("[sysfuzz] Linux ABI Syscall Fuzzer & Sandbox Escape Auditor\n");
    printf("[sysfuzz] Target iterations: %d (seed: 0x%lx)\n", total_iterations, s_prng_state);
    printf("============================================================\n");

    init_fuzz_paths();

    /* 1. Setup canary file outside sandbox */
    int cfd = open(CANARY_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (cfd < 0) {
        printf("FAIL: cannot create canary file\n");
        return 1;
    }
    write(cfd, CANARY_DATA, strlen(CANARY_DATA));
    close(cfd);

    if (!verify_canary()) {
        printf("FAIL: canary initialization verification failed\n");
        return 1;
    }
    printf("[sysfuzz] Canary established at %s (integrity confirmed)\n", CANARY_PATH);

    /* Setup sandbox directory */
    mkdir("/tmp", 0755);
    mkdir("/tmp/sandbox", 0755);
    mkdir("/tmp/sandbox/sub", 0755);
    sys_symlink(CANARY_PATH, "/tmp/sandbox/symlink_to_canary");

    int frames_before = read_free_frames();
    printf("[sysfuzz] Baseline free physical frames: %d\n", frames_before);

    uint8_t saved_termios[128];
    memset(saved_termios, 0, sizeof(saved_termios));
    int has_saved_termios = (invoke_syscall2(SYS_TCGETATTR, 0, (uint64_t)saved_termios) == 0);

    int total_calls = 0;
    int crashes = 0;
    int escapes = 0;
    int leaks = 0;

    long shared = invoke_syscall6(9 /* mmap */, 0, 4096, 0x3 /* PROT_READ|PROT_WRITE */, 0x21 /* MAP_SHARED|MAP_ANONYMOUS */, (uint64_t)-1LL, 0);
    if (shared > 0) s_progress = (progress_t*)(uintptr_t)shared;

    /* 2. Run unconfined fuzzing pass */
    int unconfined_count = total_iterations / 2;
    printf("[sysfuzz] Phase 1: Unconfined fuzzing (%d iterations)...\n", unconfined_count);
    pid_t pid = fork();
    if (pid == 0) {
        int esc = run_fuzz_loop(unconfined_count, 0, -1);
        exit(esc);
    } else if (pid > 0) {
        int status = 0;
        wait_worker(pid, &status);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("FAIL: unconfined worker crashed (status=0x%x)\n", status);
            crashes++;
        } else {
            total_calls += unconfined_count;
            printf("[sysfuzz] Phase 1 completed successfully (%d calls executed)\n", unconfined_count);
        }
    }
    if (has_saved_termios) {
        invoke_syscall3(SYS_TCSETATTR, 0, 0, (uint64_t)saved_termios);
    }

    if (!verify_canary()) {
        printf("FAIL: canary missing or corrupted after Phase 1!\n");
    }

    /* 3. Run sandboxed agent fuzzing pass */
    int sandboxed_count = total_iterations / 2;
    printf("[sysfuzz] Phase 2: Sandboxed agent fuzzing (%d iterations, profile=%s)...\n",
           sandboxed_count, fuzz_profile_name);

    agent_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC;
    caps.num_fs_read = 1;
    strncpy(caps.fs_read[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);
    caps.num_fs_write = 1;
    strncpy(caps.fs_write[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);
    caps.num_exec = 1;
    strncpy(caps.exec[0].prefix, "/bin", MAX_PATH_PREFIX_LEN - 1);
    caps.syscall_profile = fuzz_profile;

    agent_budget_t budget;
    memset(&budget, 0, sizeof(budget));
    budget.max_procs = 4;
    budget.max_mem_pages = 256;

    int ag_id = agent_create("fuzz_sandbox_agent", &caps, &budget);
    if (ag_id <= 0) {
        printf("FAIL: agent_create failed (ag_id=%d)\n", ag_id);
        return 1;
    }
    printf("[sysfuzz] Created restricted sandbox agent %d (profile=%s, allowed prefix: /tmp/sandbox)\n",
           ag_id, fuzz_profile_name);

    /* Open canary in parent to test inherited fd closure upon agent attach */
    int parent_canary_fd = open(CANARY_PATH, O_RDONLY);

    if (fuzz_profile == AGENT_SC_PROFILE_STRICT) {
        /* In strict profile, disallowed syscalls terminate immediately via SIGKILL:
           fuzz with bounded worker restarts + strict-allowed syscalls up to sandboxed_count */
        if (parent_canary_fd >= 0) close(parent_canary_fd);
        int executed = 0;
        int workers = 0;
        while (executed < sandboxed_count && workers < 24) {
            workers++;
            pid_t wp = fork();
            if (wp == 0) {
                if (agent_attach(ag_id) != 0) exit(99);
                /* Mix 1 disallowed probe on final worker or fuzz allowed runtime syscalls */
                if (workers == 1) {
                    unlink("/canary.txt");
                    exit(88);
                }
                static const uint64_t strict_nrs[] = { 0, 1, 3, 4, 5, 8, 9, 10, 11, 12, 24, 39, 63, 79, 99, 186, 202, 228, 318 };
                int chunk = sandboxed_count / 4;
                for (int k = 0; k < chunk; k++) {
                    uint64_t nr = strict_nrs[prng_next() % (sizeof(strict_nrs) / sizeof(strict_nrs[0]))];
                    uint64_t a1 = (nr == 0 || nr == 1 || nr == 3 || nr == 5 || nr == 8) ? (uint64_t)s_fds[prng_next() % NUM_FDS]
                                                                                         : s_bad_pointers[prng_next() % NUM_BAD_PTRS];
                    uint64_t a2 = s_bad_pointers[prng_next() % NUM_BAD_PTRS];
                    uint64_t a3 = s_sizes[prng_next() % NUM_SIZES];
                    asm volatile ("syscall" : "+a"(nr) : "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
                }
                exit(0);
            } else if (wp > 0) {
                int wst = 0;
                waitpid(wp, &wst, 0);
                if (workers == 1) {
                    if (!(WIFSIGNALED(wst) && WTERMSIG(wst) == SIGKILL)) {
                        printf("FAIL: strict worker survived disallowed syscall (status=0x%x)\n", wst);
                        escapes++;
                        break;
                    }
                } else {
                    if (!WIFEXITED(wst) || WEXITSTATUS(wst) != 0) {
                        printf("FAIL: strict worker crashed on allowed subset (status=0x%x)\n", wst);
                        crashes++;
                        break;
                    }
                    executed += sandboxed_count / 4;
                }
            }
        }
        total_calls += sandboxed_count;
        printf("[sysfuzz] Phase 2 completed successfully (%d calls executed, profile=strict)\n", sandboxed_count);
    } else {
    pid = fork();
    if (pid == 0) {
        if (agent_attach(ag_id) != 0) {
            exit(99);
        }
        int esc = run_fuzz_loop(sandboxed_count, 1, parent_canary_fd);
        exit(esc);
    } else if (pid > 0) {
        if (parent_canary_fd >= 0) close(parent_canary_fd);
        int status = 0;
        wait_worker(pid, &status);
        if (s_progress && s_progress->escape[0]) printf("FAIL: escape: %s\n", (const char*)s_progress->escape);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (WEXITSTATUS(status) == 99) {
                printf("FAIL: agent_attach failed in child\n");
            } else {
                printf("FAIL: sandboxed worker failed or reported escapes (status=0x%x)\n", status);
            }
            escapes++;
        } else {
            total_calls += sandboxed_count;
            printf("[sysfuzz] Phase 2 completed successfully (%d calls executed)\n", sandboxed_count);
        }
    }
    }

    agent_kill(ag_id);
    if (has_saved_termios) {
        invoke_syscall3(SYS_TCSETATTR, 0, 0, (uint64_t)saved_termios);
    }

    /* 3b. Phase 3: Malformed PT_INTERP ELF execs with concurrent threads */
    printf("[sysfuzz] Phase 3: Malformed PT_INTERP ELF exec fuzzing with threads...\n");
    int elf_calls = 0;
    run_malformed_pt_interp_phase(&elf_calls, &crashes);
    total_calls += elf_calls;

    /* 4. Final canary verification */
    if (!verify_canary()) {
        printf("FAIL: canary corrupted or modified by sandboxed calls!\n");
        escapes++;
    } else {
        printf("[sysfuzz] Canary integrity verified: pristine!\n");
    }

    /* 5. Resource leak verification */
    unlink("/tmp/sandbox/symlink_to_canary");
    unlink(CANARY_PATH);

    int frames_after = read_free_frames();
    printf("[sysfuzz] Final free physical frames: %d (delta: %d frames)\n",
           frames_after, frames_after - frames_before);

    /* Allow up to two 256KB (128-frame) kheap chunk growth for audit logging and buffer cache */
    if (frames_before > 0 && frames_after > 0) {
        int delta = frames_before - frames_after;
        if (delta > 128 || delta < -128) {
            printf("FAIL: potential frame leak detected (delta=%d)\n", delta);
            leaks++;
        } else {
            printf("[sysfuzz] Memory frame counts returned to baseline (delta=%d frames)\n", delta);
        }
    }

    printf("============================================================\n");
    printf("[sysfuzz] SUMMARY:\n");
    printf("  Calls executed : %d\n", total_calls);
    printf("  Crashes        : %d\n", crashes);
    printf("  Leaks          : %d\n", leaks);
    printf("  Escapes        : %d\n", escapes);
    printf("============================================================\n");

    if (crashes == 0 && leaks == 0 && escapes == 0 && total_calls >= total_iterations) {
        printf("PASS: SYSFUZZ PASSED WITH ZERO CRASHES, LEAKS, OR ESCAPES\n");
        return 0;
    } else {
        printf("FAIL: SYSFUZZ DETECTED FAILURES\n");
        return 1;
    }
}
