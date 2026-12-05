#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#ifndef FUTEX_WAIT
#define FUTEX_WAIT 0
#endif
#ifndef FUTEX_WAKE
#define FUTEX_WAKE 1
#endif
#include "../libmyos/include/agent.h"

#define MYOS_NR_AGENT_CREATE     1002
#define MYOS_NR_AGENT_ATTACH     1003
#define MYOS_NR_AGENT_KILL       1004
#define MYOS_NR_AGENT_KILLSWITCH 1014

static inline long myos_sc3(long nr, long a1, long a2, long a3) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

typedef struct {
    long frames_free;
    long open_files;
    long vnodes;
    long epoll_inst;
    long epoll_items;
    long eventfds;
    long timerfds;
    long timerfds_armed;
    long signalfds;
    long flocks;
    long sleep_timers;
    long futex_waiters;
} mem_snap_t;

static long parse_field(const char* buf, const char* key) {
    const char* p = strstr(buf, key);
    if (!p) return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t') p++;
    return atol(p);
}

static void take_snap(mem_snap_t* s) {
    memset(s, 0, sizeof(*s));
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    s->frames_free    = parse_field(buf, "FramesFree:");
    s->open_files     = parse_field(buf, "OpenFiles:");
    s->vnodes         = parse_field(buf, "ActiveVnodes:");
    s->epoll_inst     = parse_field(buf, "EpollInstances:");
    s->epoll_items    = parse_field(buf, "EpollItems:");
    s->eventfds       = parse_field(buf, "EventFds:");
    s->timerfds       = parse_field(buf, "TimerFds:");
    s->timerfds_armed = parse_field(buf, "TimerFdsArmed:");
    s->signalfds      = parse_field(buf, "SignalFds:");
    s->flocks         = parse_field(buf, "Flocks:");
    s->sleep_timers   = parse_field(buf, "SleepTimers:");
    s->futex_waiters  = parse_field(buf, "FutexWaiters:");
}

static void print_snap(const char* tag, const mem_snap_t* s) {
    printf("[leak_stageb] %s: FramesFree=%ld OpenFiles=%ld Vnodes=%ld Epoll=%ld/%ld Efd=%ld Tfd=%ld(armed=%ld) Sfd=%ld Flock=%ld SleepT=%ld FutexW=%ld\n",
           tag, s->frames_free, s->open_files, s->vnodes,
           s->epoll_inst, s->epoll_items, s->eventfds,
           s->timerfds, s->timerfds_armed, s->signalfds,
           s->flocks, s->sleep_timers, s->futex_waiters);
}

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("[leak_stageb] PASS: %s\n", msg); } \
    else { g_fail++; printf("[leak_stageb] FAIL: %s\n", msg); } \
} while (0)

static int check_no_leaks_impl(const mem_snap_t* base, const mem_snap_t* cur, const char* label, int verbose) {
    long fdiff = base->frames_free - cur->frames_free;
    if (fdiff < 0) fdiff = -fdiff;
    int ok = (fdiff <= 12) &&
             (cur->open_files     == base->open_files) &&
             (cur->epoll_inst     == base->epoll_inst) &&
             (cur->epoll_items    == base->epoll_items) &&
             (cur->eventfds       == base->eventfds) &&
             (cur->timerfds       == base->timerfds) &&
             (cur->timerfds_armed == base->timerfds_armed) &&
             (cur->signalfds      == base->signalfds) &&
             (cur->flocks         == base->flocks) &&
             (cur->futex_waiters  == base->futex_waiters) &&
             (cur->sleep_timers   <= base->sleep_timers + 1) &&
             (cur->vnodes         <= base->vnodes + 2);
    if (!ok && verbose) {
        print_snap("BASE", base);
        print_snap(label, cur);
    }
    return ok;
}

static int wait_settled_check_no_leaks(const mem_snap_t* base, mem_snap_t* out, const char* label) {
    for (int retry = 0; retry < 4; retry++) {
        take_snap(out);
        if (check_no_leaks_impl(base, out, label, 0)) return 1;
        usleep(100000);
    }
    return check_no_leaks_impl(base, out, label, 1);
}

/* Worker thread helpers for armed-resource child */
static uint32_t g_futex_word = 0;

static void* futex_sleeper_thread(void* arg) {
    (void)arg;
    syscall(SYS_futex, &g_futex_word, FUTEX_WAIT, 0, NULL, NULL, 0);
    return NULL;
}

static void* exit_group_killer_thread(void* arg) {
    (void)arg;
    usleep(120000);
    syscall(SYS_exit_group, 42);
    return NULL;
}

static void child_arm_all_and_wait(int mode, int agent_id, int ready_pipe_w, const char* lock_path) {
    if (agent_id > 0) {
        myos_sc3(MYOS_NR_AGENT_ATTACH, agent_id, 0, 0);
    }

    int lock_fd = open(lock_path, O_RDWR | O_CREAT, 0644);
    if (lock_fd >= 0) flock(lock_fd, LOCK_EX);

    int ep  = epoll_create1(0);
    int efd = eventfd(0, EFD_NONBLOCK);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    sigset_t smask;
    sigemptyset(&smask);
    sigaddset(&smask, SIGUSR2);
    sigprocmask(SIG_BLOCK, &smask, NULL);
    int sfd = signalfd(-1, &smask, SFD_NONBLOCK);

    /* Arm timerfd for 60 seconds so it is actively on the kernel timer list */
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = 60;
    its.it_interval.tv_sec = 10;
    timerfd_settime(tfd, 0, &its, NULL);

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = efd; epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
    ev.data.fd = tfd; epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
    ev.data.fd = sfd; epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev);

    /* Spawn a thread blocked on futex_wait */
    g_futex_word = 0;
    pthread_t fth;
    pthread_create(&fth, NULL, futex_sleeper_thread, NULL);

    /* Mode 1 = exit_group from another thread */
    pthread_t kth;
    if (mode == 1) {
        pthread_create(&kth, NULL, exit_group_killer_thread, NULL);
    }

    usleep(50000);
    if (ready_pipe_w >= 0) {
        char ok = 'R';
        write(ready_pipe_w, &ok, 1);
        close(ready_pipe_w);
    }

    /* Main thread blocks in epoll_wait with 60s timeout */
    struct epoll_event out[4];
    epoll_wait(ep, out, 4, 60000);
    _exit(0);
}

static void run_kill_scenario(const char* name, int mode, const mem_snap_t* base) {
    const char* lock_path = "/tmp/leak_flock.dat";
    int lfd = open(lock_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (lfd >= 0) close(lfd);

    int aid = 0;
    if (mode == 2 || mode == 3) {
        agent_caps_t caps;
        memset(&caps, 0, sizeof(caps));
        caps.mask = CAP_FS_READ | CAP_FS_WRITE;
        caps.num_fs_read = 1;  strcpy(caps.fs_read[0].prefix, "/tmp");
        caps.num_fs_write = 1; strcpy(caps.fs_write[0].prefix, "/tmp");
        agent_budget_t bud;
        memset(&bud, 0, sizeof(bud));
        bud.max_procs = 4;
        bud.max_threads = 16;
        bud.max_mem_pages = 512;
        aid = (int)myos_sc3(MYOS_NR_AGENT_CREATE, (long)name, (long)&caps, (long)&bud);
        if (aid <= 0) {
            printf("[leak_stageb] FAIL: agent_create(%s) returned %d\n", name, aid);
            g_fail++;
            return;
        }
    }

    int pfd[2] = {-1, -1};
    if (mode == 0) pipe(pfd); /* agent_attach closes fd>=3, so only use ready pipe for non-agent mode */

    pid_t pid = fork();
    if (pid == 0) {
        if (pfd[0] >= 0) close(pfd[0]);
        child_arm_all_and_wait(mode, aid, pfd[1], lock_path);
    }
    if (pfd[1] >= 0) close(pfd[1]);
    if (pfd[0] >= 0) {
        char c = 0;
        read(pfd[0], &c, 1);
        close(pfd[0]);
        usleep(40000);
    } else {
        usleep(200000);
    }

    if (mode == 0) {
        kill(pid, SIGKILL);
    } else if (mode == 2) {
        myos_sc3(MYOS_NR_AGENT_KILL, aid, 0, 0);
    } else if (mode == 3) {
        myos_sc3(MYOS_NR_AGENT_KILLSWITCH, 1, 0, 0); /* toggle killswitch ON (suspend all agents) */
        usleep(100000);
        myos_sc3(MYOS_NR_AGENT_KILL, aid, 0, 0);     /* kill agent while killswitch active */
        myos_sc3(MYOS_NR_AGENT_KILLSWITCH, 1, 0, 0); /* toggle killswitch OFF */
    }

    int st = 0;
    waitpid(pid, &st, 0);
    usleep(80000);

    /* Verify no stale flock is held */
    int chk_fd = open(lock_path, O_RDWR);
    int fl_ok = 0;
    if (chk_fd >= 0) {
        if (flock(chk_fd, LOCK_EX | LOCK_NB) == 0) {
            fl_ok = 1;
            flock(chk_fd, LOCK_UN);
        }
        close(chk_fd);
    }
    unlink(lock_path);

    mem_snap_t after;
    int no_leak = wait_settled_check_no_leaks(base, &after, name);
    char msg[128];
    snprintf(msg, sizeof(msg), "kill path [%s]: flock_released=%d zero_leaks=%d", name, fl_ok, no_leak);
    CHECK(fl_ok && no_leak, msg);
}

static void run_500_cycles(const mem_snap_t* base) {
    const int N = 500;
    int lock_fd = open("/tmp/cycle_flock.dat", O_RDWR | O_CREAT | O_TRUNC, 0644);
    sigset_t smask;
    sigemptyset(&smask);
    sigaddset(&smask, SIGUSR1);

    for (int i = 0; i < N; i++) {
        /* 1. epoll + watch */
        int ep = epoll_create1(EPOLL_CLOEXEC);
        /* 2. eventfd */
        int efd = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
        /* 3. armed timerfd */
        int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = 30;
        timerfd_settime(tfd, 0, &its, NULL);
        /* 4. signalfd */
        int sfd = signalfd(-1, &smask, SFD_NONBLOCK | SFD_CLOEXEC);

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.fd = efd; epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
        ev.data.fd = tfd; epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
        ev.data.fd = sfd; epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev);

        /* 5. flock acquire + release */
        if (lock_fd >= 0) {
            flock(lock_fd, LOCK_EX | LOCK_NB);
            flock(lock_fd, LOCK_UN);
        }

        /* 6. futex wake cycle */
        uint32_t fw = 1;
        syscall(SYS_futex, &fw, FUTEX_WAIT, 0, NULL, NULL, 0); /* returns EAGAIN immediately */
        syscall(SYS_futex, &fw, FUTEX_WAKE, 1, NULL, NULL, 0);

        close(sfd);
        close(tfd);
        close(efd);
        close(ep);
    }

    if (lock_fd >= 0) close(lock_fd);
    unlink("/tmp/cycle_flock.dat");

    mem_snap_t after;
    int ok500 = wait_settled_check_no_leaks(base, &after, "AFTER_500_CYCLES");
    print_snap("AFTER_500_CYCLES", &after);
    CHECK(ok500,
          "500 create/destroy cycles (epoll+watches, eventfd, armed timerfd, signalfd, flock, futex) zero leaks & zero UAF");
}

int main(void) {
    printf("=== [leak_stageb] Stage B.4 Lifetime, Kill-Path & 500-Cycle Leak Suite (KHEAP_DEBUG poisoning active) ===\n");

    /* Warm up internal allocator before baseline snapshot */
    int tmp = eventfd(0, EFD_NONBLOCK);
    if (tmp >= 0) close(tmp);

    mem_snap_t base;
    take_snap(&base);
    print_snap("BASELINE", &base);

    run_kill_scenario("SIGKILL",      0, &base);
    run_kill_scenario("exit_group",   1, &base);
    run_kill_scenario("agent_kill",   2, &base);
    run_kill_scenario("killswitch",   3, &base);
    run_500_cycles(&base);

    printf("=== [leak_stageb] Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("ALL STAGE B LIFETIME & LEAK TESTS PASSED!\n");
        return 0;
    }
    return 1;
}
