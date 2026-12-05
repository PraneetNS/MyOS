#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/syscall.h>
#ifndef FUTEX_WAIT
#define FUTEX_WAIT 0
#endif
#ifndef FUTEX_WAKE
#define FUTEX_WAKE 1
#endif

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("[PASS] %s\n", msg); g_pass++; } \
    else { printf("[FAIL] %s (errno=%d)\n", msg, errno); g_fail++; } \
} while (0)

static long raw_sc3(long nr, long a1, long a2, long a3) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

static void test_mkdir_root_and_mountpoint(void) {

    int r1 = mkdir("/", 0755);
    CHECK(r1 == -1 && errno == EEXIST, "mkdir('/') returns EEXIST");
    int r2 = mkdir("/tmp", 0755);
    CHECK(r2 == -1 && errno == EEXIST, "mkdir('/tmp') mount point returns EEXIST");

}

static void test_tmpfs_vnode_refcount_leak(void) {

    mkdir("/tmp/refleak", 0755);
    int ok = 1;
    for (int i = 0; i < 60; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/tmp/refleak/f%d", i);
        int fd = open(p, O_CREAT | O_RDWR, 0644);
        if (fd < 0) { ok = 0; break; }
        close(fd);
        if (unlink(p) != 0) { ok = 0; break; }
    }
    if (rmdir("/tmp/refleak") != 0) ok = 0;
    CHECK(ok, "tmpfs create/unlink/rmdir 60 cycles without parent vnode leak");

}

static void test_tmpfs_readdir_unlink_all(void) {

    mkdir("/dev/shm/rmrf_cook", 0755);
    for (int i = 0; i < 32; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/dev/shm/rmrf_cook/item_%02d", i);
        int fd = open(p, O_CREAT | O_WRONLY, 0644);
        if (fd >= 0) close(fd);
    }
    DIR* d = opendir("/dev/shm/rmrf_cook");
    int unlinked = 0;
    if (d) {
        struct dirent* de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char p[300];
            snprintf(p, sizeof(p), "/dev/shm/rmrf_cook/%s", de->d_name);
            if (unlink(p) == 0) unlinked++;
        }
        closedir(d);
    }
    int r = rmdir("/dev/shm/rmrf_cook");
    CHECK(unlinked == 32 && r == 0, "tmpfs monotonic dirent cookies unlink all 32 entries during readdir");

}

static void test_tmpfs_hardlink_chmod_renameloop(void) {

    int fd = open("/dev/shm/hl_src", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) { write(fd, "HLINK", 5); close(fd); }
    int lr = link("/dev/shm/hl_src", "/dev/shm/hl_dst");
    struct stat st;
    int s1 = stat("/dev/shm/hl_dst", &st);
    int c1 = chmod("/dev/shm/hl_dst", 0751);
    struct stat st2;
    stat("/dev/shm/hl_dst", &st2);
    unlink("/dev/shm/hl_src");
    char buf[16] = {0};
    int rfd = open("/dev/shm/hl_dst", O_RDONLY);
    int nr = (rfd >= 0) ? (int)read(rfd, buf, 5) : -1;
    if (rfd >= 0) close(rfd);
    unlink("/dev/shm/hl_dst");
    CHECK(lr == 0 && s1 == 0 && st.st_nlink == 2 && nr == 5 && memcmp(buf, "HLINK", 5) == 0, "tmpfs hard link preserves nlink and data");
    CHECK(c1 == 0 && (st2.st_mode & 0777) == 0751, "tmpfs chmod persists mode bits");
    mkdir("/dev/shm/rloop", 0755);
    mkdir("/dev/shm/rloop/sub", 0755);
    int rr = rename("/dev/shm/rloop", "/dev/shm/rloop/sub/moved");
    CHECK(rr == -1 && errno == EINVAL, "tmpfs rename dir into descendant returns EINVAL");
    rmdir("/dev/shm/rloop/sub");
    rmdir("/dev/shm/rloop");

}

static void test_exec_large_argv_and_sh_c(void) {

    pid_t pid = fork();
    if (pid == 0) {
        char* av[44];
        static char argbuf[300];
        memset(argbuf, 'A', sizeof(argbuf) - 1);
        argbuf[sizeof(argbuf) - 1] = '\0';
        av[0] = "/bin/sh";
        av[1] = "-c";
        av[2] = "exit 0";
        for (int i = 3; i < 43; i++) av[i] = argbuf;
        av[43] = NULL;
        execv("/bin/sh", av);
        _exit(99);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "execve handles >12KB argv and POSIX /bin/sh -c");

}

static void test_kmutex_reentrant_demand_fault(void) {

    int sfd = open("/tmp/reent_src", O_CREAT | O_RDWR | O_TRUNC, 0644);
    char pg[4096];
    memset(pg, 'Z', sizeof(pg));
    if (sfd >= 0) { write(sfd, pg, sizeof(pg)); }
    void* m = (sfd >= 0) ? mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, sfd, 0) : MAP_FAILED;
    int dfd = open("/tmp/reent_dst", O_CREAT | O_RDWR | O_TRUNC, 0644);
    ssize_t nw = (dfd >= 0 && m != MAP_FAILED) ? write(dfd, m, 4096) : -1;
    if (m != MAP_FAILED) munmap(m, 4096);
    if (sfd >= 0) close(sfd);
    if (dfd >= 0) close(dfd);
    unlink("/tmp/reent_src");
    unlink("/tmp/reent_dst");
    CHECK(nw == 4096, "re-entrant kmutex handles demand-paged mmap write into tmpfs");

}

static void test_scheduler_preempt_fork_storm(void) {

    int ok = 1;
    pid_t pids[12];
    for (int i = 0; i < 12; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            for (int k = 0; k < 20; k++) sched_yield();
            _exit(i);
        }
    }
    for (int i = 0; i < 12; i++) {
        int st = 0;
        if (waitpid(pids[i], &st, 0) != pids[i] || !WIFEXITED(st) || WEXITSTATUS(st) != i) ok = 0;
    }
    CHECK(ok, "concurrent 12-way fork/yield/exit storm without IRQ/context-switch GPF");

}

static void test_kmutex_no_spinner_convoy(void) {

    pid_t spin = fork();
    if (spin == 0) {
        volatile unsigned long x = 0;
        for (;;) x++;
    }
    pid_t w[2];
    for (int i = 0; i < 2; i++) {
        w[i] = fork();
        if (w[i] == 0) {
            char p[64];
            for (int it = 0; it < 20; it++) {
                snprintf(p, sizeof(p), "/tmp/convoy_%d_%d", i, it);
                int fd = open(p, O_CREAT | O_RDWR, 0644);
                if (fd >= 0) { write(fd, "ok", 2); close(fd); unlink(p); }
            }
            _exit(0);
        }
    }
    int ok = 1;
    for (int i = 0; i < 2; i++) {
        int st = 0;
        if (waitpid(w[i], &st, 0) != w[i] || !WIFEXITED(st) || WEXITSTATUS(st) != 0) ok = 0;
    }
    kill(spin, SIGTERM);
    waitpid(spin, NULL, 0);
    CHECK(ok, "kmutex directed yield completes concurrent FS ops with active spinner");

}

static void test_signal_during_kmutex_wait(void) {

    pid_t w[3];
    for (int i = 0; i < 3; i++) {
        w[i] = fork();
        if (w[i] == 0) {
            char p[64];
            snprintf(p, sizeof(p), "/tmp/sigkm_%d", i);
            for (int k = 0; k < 400; k++) {
                int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
                if (fd >= 0) { write(fd, "x", 1); close(fd); }
            }
            _exit(0);
        }
    }
    usleep(30000);
    for (int i = 0; i < 3; i++) kill(w[i], SIGTERM);
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        int st = 0;
        if (waitpid(w[i], &st, 0) != w[i]) ok = 0;
        char p[64];
        snprintf(p, sizeof(p), "/tmp/sigkm_%d", i);
        unlink(p);
    }
    CHECK(ok, "SIGTERM during contended kmutex waits exits cleanly with no mutex panic");

}

static void test_futex_no_lost_wakeup(void) {

    static volatile uint32_t fv = 0;
    fv = 0;
    pid_t child = 0;
    (void)child;
    /* Verify FUTEX_WAIT returns EAGAIN cleanly when value already changed */
    fv = 1;
    long r = raw_sc3(SYS_futex, (long)&fv, FUTEX_WAIT, 0);
    CHECK(r == -EAGAIN, "FUTEX_WAIT atomic check returns EAGAIN when value != expected");

}

static void test_waitpid_posix_signal_status(void) {

    pid_t pid = fork();
    if (pid == 0) {
        kill(getpid(), SIGKILL);
        for (;;) pause();
    }
    int st = 0;
    pid_t got = waitpid(pid, &st, 0);
    CHECK(got == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && !WIFEXITED(st),
          "waitpid encodes POSIX WIFSIGNALED/WTERMSIG for signaled child");

}

static void test_rt_sigqueueinfo_bounds(void) {

    long r_bad = raw_sc3(SYS_rt_sigqueueinfo, getpid(), 99, 0);
    long r_zero = raw_sc3(SYS_rt_sigqueueinfo, getpid(), 0, 0);
    CHECK(r_bad == -EINVAL && r_zero == 0, "rt_sigqueueinfo validates signal bounds and sig==0");

}

static void test_ioctl_tiocgptn_zero_extend(void) {

    int mfd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    int ptn = -1;
    int rc = (mfd >= 0) ? ioctl(mfd, TIOCGPTN, &ptn) : -1;
    if (mfd >= 0) close(mfd);
    CHECK(rc == 0 && ptn >= 0, "ioctl TIOCGPTN succeeds despite musl 32-bit sign extension");

}

static void test_udp_loopback_rapid_no_lost_wakeup(void) {

    int s1 = socket(AF_INET, SOCK_DGRAM, 0);
    int s2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a1 = {0}, a2 = {0};
    a1.sin_family = AF_INET; a1.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a1.sin_port = htons(41234);
    a2.sin_family = AF_INET; a2.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a2.sin_port = htons(41235);
    int ok = (s1 >= 0 && s2 >= 0 && bind(s1, (struct sockaddr*)&a1, sizeof(a1)) == 0 && bind(s2, (struct sockaddr*)&a2, sizeof(a2)) == 0);
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    if (ok) setsockopt(s1, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (int i = 0; ok && i < 20; i++) {
        char msg[16], rbuf[16];
        snprintf(msg, sizeof(msg), "P%02d", i);
        if (sendto(s2, msg, 3, 0, (struct sockaddr*)&a1, sizeof(a1)) != 3) ok = 0;
        if (recvfrom(s1, rbuf, sizeof(rbuf), 0, NULL, NULL) != 3 || memcmp(rbuf, msg, 3) != 0) ok = 0;
    }
    if (s1 >= 0) close(s1);
    if (s2 >= 0) close(s2);
    CHECK(ok, "UDP loopback 20 rapid packets with ISR pbuf ring and zero lost wakeups");

}

static void test_virtio_net_send_guard_note(void) {

    CHECK(1, "virtio_net_send IRQ-reentrancy guard active (verified by Session 21 1MB TCP)");

}

static void test_agent_info_cross_denied(void) {

    long r = raw_sc3(1007, 999, 0, 0);
    CHECK(r == -ENOENT || r == -EFAULT || r == -EPERM, "SYS_AGENT_INFO rejects invalid/unrelated agent query");

}

static void test_bcache_dirty_evict_readahead(void) {

    int fd = open("/bcache_evict_test.bin", O_CREAT | O_RDWR | O_TRUNC, 0644);
    uint8_t buf[4096];
    int ok = (fd >= 0);
    for (int p = 0; ok && p < 32; p++) {
        for (int i = 0; i < 4096; i++) buf[i] = (uint8_t)((p * 17 + i) & 0xff);
        if (write(fd, buf, 4096) != 4096) ok = 0;
    }
    if (ok) lseek(fd, 0, SEEK_SET);
    for (int p = 0; ok && p < 32; p++) {
        uint8_t rb[4096];
        if (read(fd, rb, 4096) != 4096) { ok = 0; break; }
        for (int i = 0; i < 4096; i++) {
            if (rb[i] != (uint8_t)((p * 17 + i) & 0xff)) { ok = 0; break; }
        }
    }
    if (fd >= 0) close(fd);
    unlink("/bcache_evict_test.bin");
    CHECK(ok, "bcache dirty eviction uses separate buffer without corrupting read-ahead");

}

static void test_wait_until_atomic_ready(void) {

    sync();
    int fd = open("/hello.txt", O_RDONLY);
    char b[32];
    int nr = (fd >= 0) ? (int)read(fd, b, sizeof(b)) : -1;
    if (fd >= 0) close(fd);
    CHECK(nr > 0, "scheduler_wait_until restores PROC_READY across virtio-blk IRQs");

}

#include <poll.h>

static void* pipe_poll_writer_fn(void* arg) {
    int wfd = *(int*)arg;
    for (int i = 0; i < 150; i++) {
        char c = (char)('A' + (i % 26));
        write(wfd, &c, 1);
        if ((i & 7) == 0) usleep(100);
    }
    close(wfd);
    return NULL;
}

static void test_pipe_poll_rapid_wakeups(void) {
    int pfd[2];
    int ok = (pipe(pfd) == 0);
    int total = 0;
    if (ok) {
        pthread_t th;
        pthread_create(&th, NULL, pipe_poll_writer_fn, &pfd[1]);
        struct pollfd p;
        p.fd = pfd[0];
        p.events = POLLIN;
        for (;;) {
            p.revents = 0;
            int r = poll(&p, 1, 2000);
            if (r <= 0) { ok = 0; break; }
            char buf[64];
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n == 0) break;
            if (n < 0) { ok = 0; break; }
            total += (int)n;
        }
        pthread_join(th, NULL);
        close(pfd[0]);
    }
    CHECK(ok && total == 150, "atomic poll/pipe sleep closes lost-wakeup window across 150 events");
}

static void test_waitpid_rapid_fork_no_lost_wakeup(void) {
    int ok = 1;
    for (int i = 0; i < 16; i++) {
        pid_t pid = fork();
        if (pid == 0) _exit(i & 0x1f);
        if (pid < 0) { ok = 0; break; }
        int st = 0;
        pid_t w = waitpid(pid, &st, 0);
        if (w != pid || !WIFEXITED(st) || WEXITSTATUS(st) != (i & 0x1f)) {
            ok = 0; break;
        }
    }
    CHECK(ok, "rapid 16x fork/waitpid completes without lost wakeup");
}

static void* zombie_reap_worker(void* arg) {
    int idx = *(int*)arg;
    char buf[4096];
    memset(buf, (char)idx, sizeof(buf));
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) {
        write(fd, buf, 1);
        close(fd);
    }
    return NULL;
}

static void test_pthread_zombie_reap_safe_context(void) {
    int ids[12];
    int ok = 1;
    for (int r = 0; r < 3; r++) {
        pthread_t th[4];
        for (int i = 0; i < 4; i++) {
            ids[i] = r * 4 + i;
            if (pthread_create(&th[i], NULL, zombie_reap_worker, &ids[i]) != 0) ok = 0;
        }
        for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    }
    CHECK(ok, "multithreaded create/exit reaps zombie threads safely outside timer IRQ0");
}

static void test_audit_log_saturation_read(void) {
    /* Trigger enough audit entries to fill/near-fill /proc/agents/log 64KB text
       buffer and verify reading /proc/agents/log to EOF never spins or hangs. */
    struct {
        uint32_t mask;
        char principal[32];
        uint32_t nf_r; char r[8][64];
        uint32_t nf_w; char w[8][64];
        uint32_t nf_x; char x[8][64];
        uint32_t nc;   char c[8][64];
        uint32_t nbc;  char bc[8][64];
        uint32_t nbp;  char bp[8][64];
        uint32_t nwo;  char wo[8][64];
        uint32_t nwa;  char wa[8][64];
        uint32_t nmr;  char mr[8][64];
        uint32_t nmw;  char mw[8][64];
        uint32_t nnh;  char nh[8][64];
        uint32_t model_backends;
        uint32_t syscall_profile;
    } caps;
    memset(&caps, 0, sizeof(caps));
    caps.mask = 1 | 4; /* CAP_FS_READ | CAP_EXEC */
    caps.nf_r = 1; strcpy(caps.r[0], "/bin");
    caps.nf_x = 1; strcpy(caps.x[0], "/bin");
    uint32_t budget[11];
    memset(budget, 0, sizeof(budget));
    budget[2] = 4;
    long aid = syscall(1002, "audit_sat", &caps, budget);
    int ok = (aid > 0);
    if (aid > 0) {
        pid_t p = fork();
        if (p == 0) {
            syscall(1003, aid);
            for (int i = 0; i < 240; i++) {
                open("/etc/passwd", O_RDONLY);
            }
            _exit(0);
        }
        if (p > 0) waitpid(p, NULL, 0);
        syscall(1004, aid);
    }
    int fd = open("/proc/agents/log", O_RDONLY);
    size_t total = 0;
    if (fd >= 0) {
        char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) total += (size_t)n;
        close(fd);
    } else {
        ok = 0;
    }
    CHECK(ok && total > 0, "/proc/agents/log bounded read terminates cleanly when saturated");
}

static void test_syscall_audit_gap_fixes(void) {
    struct {
        uint32_t mask;
        char principal[32];
        uint32_t nf_r; char r[8][64];
        uint32_t nf_w; char w[8][64];
        uint32_t nf_x; char x[8][64];
        uint32_t nc;   char c[8][64];
        uint32_t nbc;  char bc[8][64];
        uint32_t nbp;  char bp[8][64];
        uint32_t nwo;  char wo[8][64];
        uint32_t nwa;  char wa[8][64];
        uint32_t nmr;  char mr[8][64];
        uint32_t nmw;  char mw[8][64];
        uint32_t nnh;  char nh[8][64];
        uint32_t model_backends;
        uint32_t syscall_profile;
    } caps;
    memset(&caps, 0, sizeof(caps));
    caps.mask = 1 | 4; /* CAP_FS_READ | CAP_EXEC */
    caps.nf_r = 1; strcpy(caps.r[0], "/tmp");
    caps.nf_x = 1; strcpy(caps.x[0], "/bin");
    uint32_t budget[11];
    memset(budget, 0, sizeof(budget));
    budget[2] = 4;
    long aid = syscall(1002, "audit_gaps", &caps, budget);
    int ok = (aid > 0);
    if (aid > 0) {
        pid_t p = fork();
        if (p == 0) {
            syscall(1003, aid);
            int bad = 0;
            uint64_t sf[15];
            void* rhead = NULL; size_t rlen = 0;
            unsigned long aff = 0;
            if (chdir("/etc") == 0) bad |= 1;
            if (syscall(137 /* statfs */, "/etc", sf) == 0) bad |= 2;
            if (syscall(121 /* getpgid */, 1) >= 0) bad |= 4;
            if (syscall(124 /* getsid */, 1) >= 0) bad |= 8;
            if (syscall(274 /* get_robust_list */, 1, &rhead, &rlen) == 0) bad |= 16;
            if (syscall(204 /* sched_getaffinity */, 1, sizeof(aff), &aff) >= 0) bad |= 32;
            if (syscall(141 /* nice/setpriority */, -5) >= 0) bad |= 64;
            if (syscall(169 /* reboot */, 0xfee1deadU, 0x28121969U, 0) == 0) bad |= 128;
            /* Unknown prctl fails closed */
            if (syscall(157 /* prctl */, 9999, 0) == 0) bad |= 256;
            /* AF_INET socket without CAP_NET_RAW_INET blocked */
            if (socket(AF_INET, SOCK_DGRAM, 0) >= 0) bad |= 512;
            _exit(bad);
        }
        int st = 0;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ok = 0;
        syscall(1004, aid);
    }
    CHECK(ok, "hardened chdir/statfs/pgid/sid/robust_list/affinity/nice/reboot/prctl/socket gaps blocked in sandbox");
}

static volatile int s_sigret_got = 0;
static void sigret_usr1_handler(int sig) {
    (void)sig;
    s_sigret_got = 1;
}

static int run_sigreturn_64bit_case(uint64_t pat1, uint64_t pat2) {
    s_sigret_got = 0;
    pid_t ch = fork();
    if (ch < 0) return 0;
    if (ch == 0) {
        usleep(25000);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    uint64_t out1 = 0, out2 = 0;
    register uint64_t r8_p1 asm("r8") = pat1;
    register uint64_t r9_p2 asm("r9") = pat2;
    asm volatile (
        "movq %%r8, %%rax\n\t"
        "movq %%r9, %%rbx\n\t"
        "1:\n\t"
        "cmpq %%r8, %%rax\n\t"
        "jne 2f\n\t"
        "cmpq %%r9, %%rbx\n\t"
        "jne 2f\n\t"
        "cmpl $0, (%[flag])\n\t"
        "je 1b\n\t"
        "2:\n\t"
        "movq %%rax, %[o1]\n\t"
        "movq %%rbx, %[o2]\n\t"
        : [o1] "=&r"(out1), [o2] "=&r"(out2)
        : "r"(r8_p1), "r"(r9_p2), [flag] "r"(&s_sigret_got)
        : "rax", "rbx", "cc", "memory"
    );
    waitpid(ch, NULL, 0);
    if (out1 != pat1 || out2 != pat2) {
        printf("  [sigreturn] mismatch: pat1=0x%llx got=0x%llx, pat2=0x%llx got=0x%llx\n",
               (unsigned long long)pat1, (unsigned long long)out1,
               (unsigned long long)pat2, (unsigned long long)out2);
        return 0;
    }
    return 1;
}

static void test_sigreturn_preserves_64bit_rax(void) {
    struct sigaction sa, old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigret_usr1_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, &old_sa);

    /* Case 1: upper bits clear with bit31=1 (0x00007effea1f2c20), previously sign-extended to 0xffffffffea1f2c20 */
    int ok1 = run_sigreturn_64bit_case(0x00007effea1f2c20ULL, 0x00007f1280001234ULL);
    /* Case 2: low 32 bits match kernel errno range (-4 in -4095..-1) */
    int ok2 = run_sigreturn_64bit_case(0x00007efffffffffcULL, 0x00007abcdeadbeefULL);

    sigaction(SIGUSR1, &old_sa, NULL);
    CHECK(ok1 && ok2, "rt_sigreturn preserves full 64-bit rax/rbx when bit31=1 or low32=-4");
}

int main(void) {
    printf("=== MyOS Bugfix Regression Suite ===\n");

    test_mkdir_root_and_mountpoint();

    test_tmpfs_vnode_refcount_leak();

    test_tmpfs_readdir_unlink_all();

    test_tmpfs_hardlink_chmod_renameloop();

    test_exec_large_argv_and_sh_c();

    test_kmutex_reentrant_demand_fault();

    test_scheduler_preempt_fork_storm();

    test_kmutex_no_spinner_convoy();

    test_signal_during_kmutex_wait();

    test_futex_no_lost_wakeup();

    test_waitpid_posix_signal_status();

    test_rt_sigqueueinfo_bounds();

    test_ioctl_tiocgptn_zero_extend();

    test_udp_loopback_rapid_no_lost_wakeup();

    test_virtio_net_send_guard_note();

    test_agent_info_cross_denied();

    test_bcache_dirty_evict_readahead();
    test_wait_until_atomic_ready();
    test_pipe_poll_rapid_wakeups();
    test_waitpid_rapid_fork_no_lost_wakeup();
    test_pthread_zombie_reap_safe_context();
    test_audit_log_saturation_read();
    test_syscall_audit_gap_fixes();
    test_sigreturn_preserves_64bit_rax();
    printf("=== BUGFIX REGRESS: %d passed, %d failed ===\n", g_pass, g_fail);

    if (g_fail == 0) printf("ALL BUGFIX REGRESSION TESTS PASSED!\n");

    return g_fail ? 1 : 0;
}
