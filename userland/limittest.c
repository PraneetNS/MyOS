#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include "../libmyos/include/agent.h"

#define MYOS_NR_AGENT_CREATE 1002
#define MYOS_NR_AGENT_ATTACH 1003
#define MYOS_NR_AGENT_KILL   1004

static inline long myos_sc3(long nr, long a1, long a2, long a3) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

static long read_meminfo_field(const char* key) {
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return -1;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    char* p = strstr(buf, key);
    if (!p) return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t') p++;
    return atol(p);
}

static int count_audit_budget_exceeded(void) {
    int fd = open("/proc/agents/log", O_RDONLY);
    if (fd < 0) return 0;
    static char buf[65536];
    ssize_t total = 0;
    while (total < (ssize_t)sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    close(fd);
    buf[total] = '\0';
    int cnt = 0;
    char* p = buf;
    while ((p = strstr(p, "BUDGET_EXCEEDED")) != NULL) {
        cnt++;
        p += 15;
    }
    return cnt;
}

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("[limittest] PASS: %s\n", msg); } \
    else { g_fail++; printf("[limittest] FAIL: %s\n", msg); } \
} while (0)

int main(void) {
    printf("=== [limittest] Stage B.3 Per-Process RLIMIT_NOFILE & Per-Agent Caps Suite ===\n");

    long base_frames = read_meminfo_field("FramesFree:");
    long base_of     = read_meminfo_field("OpenFiles:");
    long base_ep     = read_meminfo_field("EpollInstances:");
    long base_epi    = read_meminfo_field("EpollItems:");
    long base_efd    = read_meminfo_field("EventFds:");
    long base_tfd    = read_meminfo_field("TimerFds:");
    long base_sfd    = read_meminfo_field("SignalFds:");
    printf("[limittest] Baseline: FramesFree=%ld OpenFiles=%ld Epoll=%ld Items=%ld EventFds=%ld TimerFds=%ld SignalFds=%ld\n",
           base_frames, base_of, base_ep, base_epi, base_efd, base_tfd, base_sfd);

    /* 1. Per-process RLIMIT_NOFILE test in child */
    {
        pid_t pid = fork();
        if (pid == 0) {
            struct rlimit rl = { 10, 16 };
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0) _exit(10);
            struct rlimit got;
            if (getrlimit(RLIMIT_NOFILE, &got) != 0 || got.rlim_cur != 10) _exit(11);
            int fds[32], cnt = 0, got_emfile = 0;
            for (int i = 0; i < 20; i++) {
                int fd = open("/dev/null", O_RDONLY);
                if (fd < 0) {
                    if (errno == EMFILE) { got_emfile = 1; break; }
                    _exit(12);
                }
                fds[cnt++] = fd;
            }
            for (int i = 0; i < cnt; i++) close(fds[i]);
            _exit((got_emfile && cnt > 0 && cnt <= 10) ? 0 : 13);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "per-process RLIMIT_NOFILE enforced (-EMFILE at soft limit 10)");
    }

    /* 2. Per-agent caps: max_open_fds, max_epoll_watches, max_eventfds, max_timerfds, max_signalfds */
    agent_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.mask = CAP_FS_READ;
    caps.num_fs_read = 1;
    strcpy(caps.fs_read[0].prefix, "/dev");

    agent_budget_t budget;
    memset(&budget, 0, sizeof(budget));
    budget.max_procs         = 4;
    budget.max_threads       = 8;
    budget.max_mem_pages     = 512;
    budget.max_open_fds      = 6;
    budget.max_epoll_watches = 3;
    budget.max_eventfds      = 2;
    budget.max_timerfds      = 2;
    budget.max_signalfds     = 2;

    int aid = (int)myos_sc3(MYOS_NR_AGENT_CREATE, (long)"limit_agent", (long)&caps, (long)&budget);
    CHECK(aid > 0, "created agent with strict fd/epoll/eventfd/timerfd/signalfd caps");

    int audit_before = count_audit_budget_exceeded();

    /* 2a. Exhaust max_eventfds (cap=2 -> 3rd returns EDQUOT) */
    {
        pid_t pid = fork();
        if (pid == 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
            int e1 = eventfd(0, EFD_NONBLOCK);
            int e2 = eventfd(0, EFD_NONBLOCK);
            int e3 = eventfd(0, EFD_NONBLOCK);
            int err3 = errno;
            if (e1 >= 0) close(e1);
            if (e2 >= 0) close(e2);
            if (e3 >= 0) close(e3);
            _exit((e1 >= 0 && e2 >= 0 && e3 < 0 && err3 == EDQUOT) ? 0 : 21);
        }
        int st = 0; waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent max_eventfds=2 exhausted -> -EDQUOT");
    }

    /* 2b. Exhaust max_timerfds (cap=2 -> 3rd returns EDQUOT) */
    {
        pid_t pid = fork();
        if (pid == 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
            int t1 = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
            int t2 = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
            int t3 = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
            int err3 = errno;
            if (t1 >= 0) close(t1);
            if (t2 >= 0) close(t2);
            if (t3 >= 0) close(t3);
            _exit((t1 >= 0 && t2 >= 0 && t3 < 0 && err3 == EDQUOT) ? 0 : 22);
        }
        int st = 0; waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent max_timerfds=2 exhausted -> -EDQUOT");
    }

    /* 2c. Exhaust max_signalfds (cap=2 -> 3rd returns EDQUOT) */
    {
        pid_t pid = fork();
        if (pid == 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
            sigset_t mask;
            sigemptyset(&mask);
            sigaddset(&mask, SIGUSR1);
            int s1 = signalfd(-1, &mask, SFD_NONBLOCK);
            int s2 = signalfd(-1, &mask, SFD_NONBLOCK);
            int s3 = signalfd(-1, &mask, SFD_NONBLOCK);
            int err3 = errno;
            if (s1 >= 0) close(s1);
            if (s2 >= 0) close(s2);
            if (s3 >= 0) close(s3);
            _exit((s1 >= 0 && s2 >= 0 && s3 < 0 && err3 == EDQUOT) ? 0 : 23);
        }
        int st = 0; waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent max_signalfds=2 exhausted -> -EDQUOT");
    }

    /* 2d. Exhaust max_epoll_watches (cap=3 -> 4th watch returns ENOSPC) */
    {
        pid_t pid = fork();
        if (pid == 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
            int ep = epoll_create1(0);
            int f[4];
            for (int i = 0; i < 4; i++) f[i] = open("/dev/null", O_RDONLY);
            struct epoll_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.events = EPOLLIN;
            int r0 = epoll_ctl(ep, EPOLL_CTL_ADD, f[0], &ev);
            int r1 = epoll_ctl(ep, EPOLL_CTL_ADD, f[1], &ev);
            int r2 = epoll_ctl(ep, EPOLL_CTL_ADD, f[2], &ev);
            int r3 = epoll_ctl(ep, EPOLL_CTL_ADD, f[3], &ev);
            int err3 = errno;
            for (int i = 0; i < 4; i++) if (f[i] >= 0) close(f[i]);
            if (ep >= 0) close(ep);
            _exit((r0 == 0 && r1 == 0 && r2 == 0 && r3 < 0 && err3 == ENOSPC) ? 0 : 24);
        }
        int st = 0; waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent max_epoll_watches=3 exhausted -> -ENOSPC");
    }

    /* 2e. Exhaust max_open_fds (cap=6 -> 7th open returns EMFILE) */
    {
        pid_t pid = fork();
        if (pid == 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
            int fds[16], cnt = 0, got_emfile = 0;
            for (int i = 0; i < 12; i++) {
                int fd = open("/dev/null", O_RDONLY);
                if (fd < 0) {
                    if (errno == EMFILE) { got_emfile = 1; break; }
                    _exit(25);
                }
                fds[cnt++] = fd;
            }
            for (int i = 0; i < cnt; i++) close(fds[i]);
            _exit((got_emfile && cnt == 6) ? 0 : 26);
        }
        int st = 0; waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent max_open_fds=6 exhausted -> -EMFILE");
    }

    myos_sc3(MYOS_NR_AGENT_KILL, aid, 0, 0);

    int audit_after = count_audit_budget_exceeded();
    printf("[limittest] AUDIT_EVENT_BUDGET_EXCEEDED count: before=%d after=%d (delta=%d)\n",
           audit_before, audit_after, audit_after - audit_before);
    CHECK(audit_after - audit_before >= 5, "all 5 agent budget exhaustions recorded AUDIT_EVENT_BUDGET_EXCEEDED");

    /* 3. Verify kernel resources & memory returned to baseline (retry briefly for background indexd ticks) */
    long end_frames = 0, end_of = 0, end_ep = 0, end_epi = 0, end_efd = 0, end_tfd = 0, end_sfd = 0;
    long fdiff = 0;
    int baseline_ok = 0;
    for (int retry = 0; retry < 5; retry++) {
        end_frames = read_meminfo_field("FramesFree:");
        end_of     = read_meminfo_field("OpenFiles:");
        end_ep     = read_meminfo_field("EpollInstances:");
        end_epi    = read_meminfo_field("EpollItems:");
        end_efd    = read_meminfo_field("EventFds:");
        end_tfd    = read_meminfo_field("TimerFds:");
        end_sfd    = read_meminfo_field("SignalFds:");
        fdiff = base_frames - end_frames;
        if (fdiff < 0) fdiff = -fdiff;
        if (fdiff <= 12 && end_of == base_of && end_ep == base_ep && end_epi == base_epi &&
            end_efd == base_efd && end_tfd == base_tfd && end_sfd == base_sfd) {
            baseline_ok = 1;
            break;
        }
        usleep(100000);
    }
    printf("[limittest] Post-test: FramesFree=%ld OpenFiles=%ld Epoll=%ld Items=%ld EventFds=%ld TimerFds=%ld SignalFds=%ld\n",
           end_frames, end_of, end_ep, end_epi, end_efd, end_tfd, end_sfd);

    CHECK(baseline_ok, "kernel memory & fd/epoll/eventfd/timerfd/signalfd counts returned to exact baseline");

    printf("=== [limittest] Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("ALL RESOURCE LIMIT TESTS PASSED!\n");
        return 0;
    }
    return 1;
}
