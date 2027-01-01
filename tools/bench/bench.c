/*
 * Microbenchmarks. One static musl program, the same file for MyOS and for Linux.
 *
 *   bench OUTPUT [DISK_DIR TMPFS_DIR [NAME...]]
 *   bench OUTPUT DISK_DIR TMPFS_DIR --limits [MOST]     how many processes and threads
 *
 * Time comes from the cycle counter, because clocks differ between the systems (MyOS: 10 ms steps) and
 * the counter does not. Each benchmark runs in a child of its own, finds a number of rounds that takes
 * about 8 ms, which is also the warm-up, and then measures SAMPLES times. A line of the output is
 *     name unit value value ...           unit: cycles per operation, or bytes per 1000 cycles
 *     name error text
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"

static const char *s_disk, *s_tmpfs, *s_self;

/* ---- system calls and time ---- */

static uint64_t r_null(uint64_t n) { LOOP(n, syscall(SYS_getppid)); }
static uint64_t r_clock(uint64_t n) { struct timespec t; LOOP(n, clock_gettime(CLOCK_MONOTONIC, &t)); }
static uint64_t r_clock_sys(uint64_t n) { struct timespec t; LOOP(n, syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t)); }
static void b_null(void) { per_op(r_null, 1 << 24, 1); }
static void b_clock(void) { per_op(r_clock, 1 << 24, 1); }
static void b_clock_sys(void) { per_op(r_clock_sys, 1 << 24, 1); }

/* How late a sleep of 1 ms ends. Not a rate, but the number that shows the timer's resolution. */
static uint64_t r_sleep(uint64_t n) { struct timespec t = { 0, 1000000 }; LOOP(n, nanosleep(&t, 0)); }
static void b_sleep(void) { per_op(r_sleep, 4, 1); }

/* ---- switching between two parties ---- */

static int s_a[2], s_b[2];
static void xfer(int fd, void* p, size_t n, int out) {
    for (size_t done = 0; done < n;) {
        ssize_t k = out ? write(fd, (char*)p + done, n - done) : read(fd, (char*)p + done, n - done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) give_up("%s: %s", out ? "write" : "read", k ? strerror(errno) : "end of file");
        done += (size_t)k;
    }
}
static void* echo(void* unused) {
    char c;
    (void)unused;
    while (read(s_a[0], &c, 1) == 1 && write(s_b[1], &c, 1) == 1) { }
    return 0;
}
static uint64_t r_pingpong(uint64_t n) { char c = 1; LOOP(n, xfer(s_a[1], &c, 1, 1); xfer(s_b[0], &c, 1, 0)); }
static void b_switch_proc(void) {
    MUST(pipe(s_a) == 0 && pipe(s_b) == 0);
    pid_t p = fork();
    MUST(p >= 0);
    if (p == 0) { close(s_a[1]); echo(0); _exit(0); }
    per_op(r_pingpong, 1 << 20, 2); /* a round is two switches */
    kill(p, SIGKILL);
    waitpid(p, 0, 0);
}
static void b_switch_thread(void) {
    pthread_t t;
    MUST(pipe(s_a) == 0 && pipe(s_b) == 0);
    MUST(pthread_create(&t, 0, echo, 0) == 0);
    per_op(r_pingpong, 1 << 20, 2);
}

static _Atomic int s_turn;
static void f_wait(int v) { while (s_turn != v) syscall(SYS_futex, &s_turn, FUTEX_WAIT_PRIVATE, !v, 0, 0, 0); }
static void f_pass(int v) { s_turn = v; syscall(SYS_futex, &s_turn, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }
static void* futex_side(void* unused) { (void)unused; for (;;) { f_wait(1); f_pass(0); } return 0; }
static uint64_t r_futex(uint64_t n) { LOOP(n, f_pass(1); f_wait(0)); }
static void b_futex(void) {
    pthread_t t;
    MUST(pthread_create(&t, 0, futex_side, 0) == 0);
    per_op(r_futex, 1 << 20, 2);
}

/* ---- streams ---- */

static char* s_buf;
static size_t s_piece;
static int s_fd;
static uint64_t r_receive(uint64_t n) { LOOP(n, xfer(s_fd, s_buf, s_piece, 0)); }
static void stream(int rfd, int wfd, size_t piece, uint64_t max) {
    s_piece = piece;
    s_fd = rfd;
    MUST((s_buf = malloc(piece)) != 0);
    memset(s_buf, 1, piece);
    pid_t p = fork();
    MUST(p >= 0);
    if (p == 0) {
        close(rfd);
        for (;;) if (write(wfd, s_buf, piece) <= 0) _exit(0);
    }
    close(wfd);
    rate(r_receive, max, (double)piece);
    kill(p, SIGKILL);
    waitpid(p, 0, 0);
}
static void b_pipe_1(void) { MUST(pipe(s_a) == 0); stream(s_a[0], s_a[1], 1, 1 << 20); }
static void b_pipe_4k(void) { MUST(pipe(s_a) == 0); stream(s_a[0], s_a[1], 4096, 1 << 16); }
static void b_pipe_1m(void) { MUST(pipe(s_a) == 0); stream(s_a[0], s_a[1], 1 << 20, 1 << 10); }

static int s_sock;
static uint64_t r_rtt(uint64_t n) { char c = 1; LOOP(n, xfer(s_sock, &c, 1, 1); xfer(s_sock, &c, 1, 0)); }
static void rtt(int mine, int other) {
    s_sock = mine;
    pid_t p = fork();
    MUST(p >= 0);
    if (p == 0) {
        char c;
        close(mine);
        while (read(other, &c, 1) == 1 && write(other, &c, 1) == 1) { }
        _exit(0);
    }
    close(other);
    per_op(r_rtt, 1 << 20, 1);
    kill(p, SIGKILL);
    waitpid(p, 0, 0);
}
static void b_unix_rtt(void) { int s[2]; MUST(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0); rtt(s[0], s[1]); }
static void b_unix_64k(void) { int s[2]; MUST(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0); stream(s[0], s[1], 65536, 1 << 14); }

static int s_connecting;
static void* connect_side(void* addr) {
    if (connect(s_connecting, addr, sizeof(struct sockaddr_in)) != 0) give_up("connect: %s", strerror(errno));
    return 0;
}
static void tcp_pair(int s[2]) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)(20000 + getpid() % 20000)), .sin_addr = { htonl(INADDR_LOOPBACK) } };
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    pthread_t t;
    MUST(l >= 0 && bind(l, (struct sockaddr*)&a, sizeof(a)) == 0 && listen(l, 1) == 0);
    MUST((s_connecting = socket(AF_INET, SOCK_STREAM, 0)) >= 0);
    MUST(pthread_create(&t, 0, connect_side, &a) == 0);
    MUST((s[1] = accept(l, 0, 0)) >= 0);
    pthread_join(t, 0);
    s[0] = s_connecting;
    setsockopt(s[0], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); /* missing in MyOS, which never waits */
    setsockopt(s[1], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    close(l);
}
static void b_tcp_rtt(void) { int s[2]; tcp_pair(s); rtt(s[0], s[1]); }
static void b_tcp_64k(void) { int s[2]; tcp_pair(s); stream(s[0], s[1], 65536, 1 << 14); }

/* ---- processes and threads ---- */

extern char** environ;
static void reap(pid_t p) {
    int st = 0;
    if (p < 0) give_up("no process: %s", strerror(errno));
    if (waitpid(p, &st, 0) != p || st != 0) give_up("the child ended with status 0x%x", st);
}
static uint64_t r_fork(uint64_t n) { LOOP(n, pid_t p = fork(); if (p == 0) _exit(0); reap(p)); }
static uint64_t r_fork_exec(uint64_t n) {
    char* const av[] = { (char*)s_self, "--exit", 0 };
    LOOP(n, pid_t p = fork(); if (p == 0) { execve(s_self, av, environ); _exit(9); } reap(p));
}
static uint64_t r_vfork_exec(uint64_t n) {
    char* const av[] = { (char*)s_self, "--exit", 0 };
    LOOP(n, pid_t p = vfork(); if (p == 0) { execve(s_self, av, environ); _exit(9); } reap(p));
}
static uint64_t r_spawn(uint64_t n) {
    char* const av[] = { (char*)s_self, "--exit", 0 };
    LOOP(n, pid_t p; if (posix_spawn(&p, s_self, 0, 0, av, environ) != 0) p = -1; reap(p));
}
static void* nothing(void* p) { return p; }
static uint64_t r_thread(uint64_t n) {
    LOOP(n, pthread_t t; int e = pthread_create(&t, 0, nothing, 0); if (e) give_up("pthread_create: %s", strerror(e)); pthread_join(t, 0));
}
static void b_fork(void) { per_op(r_fork, 4096, 1); }
static void b_fork_exec(void) { per_op(r_fork_exec, 1024, 1); }
static void b_vfork_exec(void) { per_op(r_vfork_exec, 1024, 1); }
static void b_spawn(void) { per_op(r_spawn, 1024, 1); }
static void b_thread(void) { per_op(r_thread, 8192, 1); }

/* ---- memory ---- */

static uint64_t r_mmap(uint64_t n) {
    LOOP(n, void* p = mmap(0, 16 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (p == MAP_FAILED) give_up("mmap"); munmap(p, 16 * PAGE));
}
static void b_mmap(void) { per_op(r_mmap, 1 << 18, 1); }

#define TOUCH 512
static int s_map_fd = -1;
static uint64_t r_touch(uint64_t n) {
    uint64_t sum = 0;
    for (uint64_t k = 0; k < n; k++) {
        const int file = s_map_fd >= 0;
        volatile char* p = mmap(0, TOUCH * PAGE, file ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | (file ? 0 : MAP_ANONYMOUS), s_map_fd, 0);
        if (p == MAP_FAILED) give_up("mmap: %s", strerror(errno));
        madvise((void*)p, TOUCH * PAGE, MADV_NOHUGEPAGE); /* one fault for each page is what this measures */
        if (file) madvise((void*)p, TOUCH * PAGE, MADV_RANDOM);
        uint64_t t = cycles();
        for (int i = 0; i < TOUCH; i++) { if (file) (void)p[i * PAGE]; else p[i * PAGE] = 1; }
        sum += cycles() - t;
        munmap((void*)p, TOUCH * PAGE);
    }
    return sum;
}
static void b_fault_anon(void) { per_op(r_touch, 256, TOUCH); }

static char s_path[256];
static int make_file(const char* dir, const char* name, size_t size) {
    char block[65536];
    snprintf(s_path, sizeof(s_path), "%s/%s", dir, name);
    int fd = open(s_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    MUST(fd >= 0);
    for (size_t i = 0; i < sizeof(block); i++) block[i] = (char)(i * 7 + (i >> 8));
    for (size_t at = 0; at < size; at += sizeof(block)) xfer(fd, block, sizeof(block), 1);
    return fd;
}
static void b_fault_file(void) {
    s_map_fd = make_file(s_disk, "map.tmp", TOUCH * PAGE);
    per_op(r_touch, 256, TOUCH);
    unlink(s_path);
}
static uint64_t r_cow(uint64_t n) {
    static volatile char* p;
    uint64_t sum = 0;
    if (!p) {
        p = mmap(0, TOUCH * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        MUST(p != MAP_FAILED);
        madvise((void*)p, TOUCH * PAGE, MADV_NOHUGEPAGE);
    }
    for (uint64_t k = 0; k < n; k++) {
        int hold[2];
        char c;
        for (int i = 0; i < TOUCH; i++) p[i * PAGE] = 1;
        MUST(pipe(hold) == 0);
        pid_t child = fork();
        if (child == 0) { close(hold[1]); (void)!read(hold[0], &c, 1); _exit(0); }
        close(hold[0]);
        uint64_t t = cycles();
        for (int i = 0; i < TOUCH; i++) p[i * PAGE] = 2;
        sum += cycles() - t;
        close(hold[1]);
        reap(child);
    }
    return sum;
}
static void b_cow(void) { per_op(r_cow, 256, TOUCH); }

static uint64_t r_malloc(uint64_t n) {
    static void* slot[64];
    static uint32_t x = 1;
    LOOP(n, x = x * 1103515245u + 12345u; unsigned k = (x >> 16) & 63; free(slot[k]); slot[k] = malloc(16 + ((x >> 8) & 1023)));
}
static void b_malloc(void) { per_op(r_malloc, 1 << 22, 1); }

static char *s_from, *s_to;
static size_t s_size;
static uint64_t r_memcpy(uint64_t n) { LOOP(n, memcpy(s_to, s_from, s_size); __asm__ volatile ("" ::: "memory")); }
static uint64_t r_memset(uint64_t n) { LOOP(n, memset(s_to, (int)i_, s_size); __asm__ volatile ("" ::: "memory")); }
static void mem(round_t f, size_t size) {
    s_size = size;
    MUST((s_from = aligned_alloc(PAGE, size)) && (s_to = aligned_alloc(PAGE, size)));
    memset(s_from, 1, size);
    memset(s_to, 1, size);
    rate(f, 1 << 20, (double)size);
}
static void b_memcpy_4k(void) { mem(r_memcpy, 4096); }
static void b_memcpy_4m(void) { mem(r_memcpy, 4 << 20); }
static void b_memset_4m(void) { mem(r_memset, 4 << 20); }

/* ---- files ---- */

#define FILES 100
static const char* s_dir;
static int s_what;
static uint64_t r_files(uint64_t n) {
    uint64_t sum = 0;
    char p[256];
    for (uint64_t k = 0; k < n; k++) {
        uint64_t t = cycles();
        for (int i = 0; i < FILES; i++) {
            snprintf(p, sizeof(p), "%s/b%d.tmp", s_dir, i);
            int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd < 0) give_up("create: %s", strerror(errno));
            close(fd);
        }
        uint64_t u = cycles();
        for (int i = 0; i < FILES; i++) {
            snprintf(p, sizeof(p), "%s/b%d.tmp", s_dir, i);
            if (unlink(p) != 0) give_up("unlink: %s", strerror(errno));
        }
        sum += s_what ? cycles() - u : u - t;
    }
    return sum;
}
static void files(const char* dir, int what) { s_dir = dir; s_what = what; per_op(r_files, 256, FILES); }
static void b_create_disk(void) { files(s_disk, 0); }
static void b_unlink_disk(void) { files(s_disk, 1); }
static void b_create_tmpfs(void) { files(s_tmpfs, 0); }
static void b_unlink_tmpfs(void) { files(s_tmpfs, 1); }

/* 10,000 files in one folder, which is where a linear search shows */
static uint64_t r_many(uint64_t n) {
    char p[256];
    uint64_t t = cycles();
    (void)n;
    for (int i = 0; i < 10000; i++) {
        snprintf(p, sizeof(p), "%s/many/n%d", s_dir, i);
        int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) give_up("create number %d: %s", i, strerror(errno));
        close(fd);
    }
    for (int i = 0; i < 10000; i++) {
        snprintf(p, sizeof(p), "%s/many/n%d", s_dir, i);
        if (unlink(p) != 0) give_up("unlink number %d: %s", i, strerror(errno));
    }
    return cycles() - t;
}
static void many(const char* dir) {
    s_dir = dir;
    snprintf(s_path, sizeof(s_path), "%s/many", dir);
    mkdir(s_path, 0755);
    double v[3];
    int k = 0;
    const uint64_t begin = cycles();
    while (k < 3 && (k == 0 || cycles() - begin < TOO_LONG)) v[k++] = (double)r_many(1) / 10000;
    rmdir(s_path);
    report("cycles", v, k);
}
static void b_many_disk(void) { many(s_disk); }
static void b_many_tmpfs(void) { many(s_tmpfs); }

static uint64_t r_stat(uint64_t n) { struct stat st; LOOP(n, if (stat(s_path, &st) != 0) give_up("stat")); }
static void b_stat_disk(void) { close(make_file(s_disk, "stat.tmp", 0)); per_op(r_stat, 1 << 20, 1); unlink(s_path); }
static void b_stat_tmpfs(void) { close(make_file(s_tmpfs, "stat.tmp", 0)); per_op(r_stat, 1 << 20, 1); unlink(s_path); }

static uint64_t r_readdir(uint64_t n) {
    LOOP(n, DIR* d = opendir(s_path); int k = 0; if (!d) give_up("opendir"); while (readdir(d)) k++; closedir(d); if (k < FILES) give_up("only %d entries", k));
}
static void list(const char* dir) {
    char p[300];
    snprintf(s_path, sizeof(s_path), "%s/list", dir);
    MUST(mkdir(s_path, 0755) == 0 || errno == EEXIST);
    for (int i = 0; i < FILES; i++) { snprintf(p, sizeof(p), "%s/e%d", s_path, i); int fd = open(p, O_WRONLY | O_CREAT, 0644); MUST(fd >= 0); close(fd); }
    per_op(r_readdir, 1 << 14, FILES);
    for (int i = 0; i < FILES; i++) { snprintf(p, sizeof(p), "%s/e%d", s_path, i); unlink(p); }
    rmdir(s_path);
}
static void b_readdir_disk(void) { list(s_disk); }
static void b_readdir_tmpfs(void) { list(s_tmpfs); }

#define FILE_SIZE (8 << 20)
static int s_file, s_writing, s_random, s_sync;
static uint64_t r_io(uint64_t n) {
    static char buf[65536];
    static uint32_t x = 7;
    const size_t piece = s_random ? 4096 : sizeof(buf);
    uint64_t t = cycles();
    for (uint64_t k = 0; k < n; k++) {
        for (size_t at = 0; at < (s_random ? 256 * piece : FILE_SIZE); at += piece) {
            x = x * 1103515245u + 12345u;
            const off_t pos = s_random ? (off_t)((x >> 8) % (FILE_SIZE / piece) * piece) : (off_t)at;
            const ssize_t got = s_writing ? pwrite(s_file, buf, piece, pos) : pread(s_file, buf, piece, pos);
            if (got != (ssize_t)piece) give_up("transfer of %zu gave %zd: %s", piece, got, strerror(errno));
        }
        if (s_sync && fsync(s_file) != 0) give_up("fsync: %s", strerror(errno));
    }
    return cycles() - t;
}
static void io(const char* dir, int writing, int random, int sync) {
    s_file = make_file(dir, "io.tmp", FILE_SIZE);
    fsync(s_file);
    s_writing = writing;
    s_random = random;
    s_sync = sync;
    rate(r_io, 1 << 12, random ? 256 * 4096 : FILE_SIZE);
    unlink(s_path);
}
static void b_read_disk(void) { io(s_disk, 0, 0, 0); }
static void b_write_disk(void) { io(s_disk, 1, 0, 0); }
static void b_write_disk_sync(void) { io(s_disk, 1, 0, 1); }
static void b_rread_disk(void) { io(s_disk, 0, 1, 0); }
static void b_rwrite_disk(void) { io(s_disk, 1, 1, 0); }
static void b_read_tmpfs(void) { io(s_tmpfs, 0, 0, 0); }
static void b_write_tmpfs(void) { io(s_tmpfs, 1, 0, 0); }
static void b_rread_tmpfs(void) { io(s_tmpfs, 0, 1, 0); }

/* ---- epoll: one ready among many ---- */

static int s_epoll, *s_events, s_count;
static uint64_t r_epoll(uint64_t n) {
    static uint32_t x = 3;
    uint64_t one = 1;
    struct epoll_event e;
    LOOP(n, x = x * 1103515245u + 12345u; int fd = s_events[(x >> 8) % (unsigned)s_count];
         if (write(fd, &one, 8) != 8 || epoll_wait(s_epoll, &e, 1, -1) != 1 || e.data.fd != fd || read(fd, &one, 8) != 8) give_up("epoll: %s", strerror(errno)));
}
static void epoll_n(int count) {
    struct rlimit rl = { (rlim_t)count + 64, (rlim_t)count + 64 };
    setrlimit(RLIMIT_NOFILE, &rl);
    MUST((s_events = calloc((size_t)count, sizeof(int))) != 0 && (s_epoll = epoll_create1(0)) >= 0);
    for (s_count = 0; s_count < count; s_count++) {
        int fd = s_events[s_count] = eventfd(0, 0);
        struct epoll_event e = { .events = EPOLLIN, .data = { .fd = fd } };
        if (fd < 0 || epoll_ctl(s_epoll, EPOLL_CTL_ADD, fd, &e) != 0) give_up("only %d of %d descriptors: %s", s_count, count, strerror(errno));
    }
    per_op(r_epoll, 1 << 20, 1);
}
static void b_epoll_1(void) { epoll_n(1); }
static void b_epoll_100(void) { epoll_n(100); }
static void b_epoll_10k(void) { epoll_n(10000); }

/* ---- */

static const struct { const char* name; void (*run)(void); } s_all[] = {
    { "syscall_null", b_null }, { "clock_gettime", b_clock }, { "clock_gettime_syscall", b_clock_sys }, { "sleep_1ms", b_sleep },
    { "switch_process", b_switch_proc }, { "switch_thread", b_switch_thread }, { "switch_futex", b_futex },
    { "pipe_1B", b_pipe_1 }, { "pipe_4KB", b_pipe_4k }, { "pipe_1MB", b_pipe_1m },
    { "unix_rtt", b_unix_rtt }, { "unix_64KB", b_unix_64k }, { "tcp_rtt", b_tcp_rtt }, { "tcp_64KB", b_tcp_64k },
    { "fork_wait", b_fork }, { "fork_exec_wait", b_fork_exec }, { "vfork_exec_wait", b_vfork_exec }, { "posix_spawn_wait", b_spawn },
    { "thread_create_join", b_thread }, { "mmap_munmap", b_mmap }, { "fault_anon", b_fault_anon }, { "fault_file", b_fault_file },
    { "fault_cow", b_cow }, { "malloc_free", b_malloc }, { "memcpy_4KB", b_memcpy_4k }, { "memcpy_4MB", b_memcpy_4m }, { "memset_4MB", b_memset_4m },
    { "create_disk", b_create_disk }, { "unlink_disk", b_unlink_disk }, { "create_tmpfs", b_create_tmpfs }, { "unlink_tmpfs", b_unlink_tmpfs },
    { "create_unlink_10k_disk", b_many_disk }, { "create_unlink_10k_tmpfs", b_many_tmpfs },
    { "stat_disk", b_stat_disk }, { "stat_tmpfs", b_stat_tmpfs }, { "readdir_disk", b_readdir_disk }, { "readdir_tmpfs", b_readdir_tmpfs },
    { "read_seq_disk", b_read_disk }, { "write_seq_disk", b_write_disk }, { "write_seq_fsync_disk", b_write_disk_sync },
    { "read_rand4k_disk", b_rread_disk }, { "write_rand4k_disk", b_rwrite_disk },
    { "read_seq_tmpfs", b_read_tmpfs }, { "write_seq_tmpfs", b_write_tmpfs }, { "read_rand4k_tmpfs", b_rread_tmpfs },
    { "epoll_1", b_epoll_1 }, { "epoll_100", b_epoll_100 }, { "epoll_10k", b_epoll_10k },
};

/* Nothing may stop the other benchmarks. What was not finished is a result too. */
static void too_slow(int sig) {
    static const char text[] = " error not finished in 40 s\n";
    (void)sig;
    (void)!write(fileno(s_out), text, sizeof(text) - 1);
    kill(0, SIGKILL); /* its helpers too: they are a process group */
}

/* ---- how many processes and threads ---- */

/* Free memory in KB. Linux keeps some MB of free pages in lists that it does not count, so there only many processes give a number. */
static long free_kb(void) {
    char line[128];
    long v = -1;
    int refresh = open("/proc/sys/vm/stat_refresh", O_RDONLY); /* Linux updates its counters lazily */
    if (refresh >= 0) { (void)!read(refresh, line, 1); close(refresh); }
    FILE* f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "FramesFree: %ld", &v) == 1) { v *= 4; break; }
        if (sscanf(line, "MemAvailable: %ld", &v) == 1) break;
    }
    if (f) fclose(f);
    return v;
}
static void* wait_here(void* p) { for (;;) pause(); return p; }

static void count_threads(int most) {
    pthread_t t;
    pthread_attr_t a;
    int n = 0, err = 0;
    const long before = free_kb();
    long at100 = 0, at1000 = 0;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 65536);
    for (; n < most; n++) {
        if ((err = pthread_create(&t, &a, wait_here, 0)) != 0) break;
        if (n == 99) { sleep(2); at100 = free_kb(); }
        if (n == 999) { sleep(2); at1000 = free_kb(); }
    }
    fprintf(s_out, "max_threads count %d %s\n", n, err ? strerror(err) : "stopped_here");
    if (at100) fprintf(s_out, "thread_memory KB %.1f\n", at1000 ? (double)(at100 - at1000) / 900 : (double)(before - at100) / 100);
    fflush(s_out);
    _exit(0);
}

/* Ends at `most`, because Linux would go on for very long */
static void limits(int most) {
    static pid_t child[20000];
    int n = 0, err = 0;
    long before, at100 = 0, at1000 = 0;
    pid_t p = fork(); /* threads first: Linux takes a while to free the memory of processes */
    if (p == 0) count_threads(most);
    waitpid(p, 0, 0);
    sleep(2);
    before = free_kb();
    for (; n < most; n++) {
        if ((child[n] = fork()) == 0) wait_here(0);
        if (child[n] < 0) { err = errno; break; }
        if (n == 99) { sleep(2); at100 = free_kb(); }
        if (n == 999) { sleep(2); at1000 = free_kb(); }
    }
    fseek(s_out, 0, SEEK_END);
    fprintf(s_out, "max_processes count %d %s\n", n, err ? strerror(err) : "stopped_here");
    if (at100) fprintf(s_out, "process_memory KB %.1f\n", at1000 ? (double)(at100 - at1000) / 900 : (double)(before - at100) / 100);
    for (int i = 0; i < n; i++) kill(child[i], SIGKILL);
    for (int i = 0; i < n; i++) waitpid(child[i], 0, 0);
    fclose(s_out);
    sync();
    printf("BENCH-DONE\n");
    fflush(stdout);
    _exit(0);
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--exit") == 0) return 0;
    if (argc < 2) return 2;
    s_self = argv[0];
    s_out = fopen(argv[1], "w");
    s_disk = argc > 2 ? argv[2] : ".";
    s_tmpfs = argc > 3 ? argv[3] : "/dev/shm";
    if (!s_out) return 2;
    signal(SIGPIPE, SIG_IGN);
    if (argc > 4 && strcmp(argv[4], "--limits") == 0) limits(argc > 5 ? atoi(argv[5]) : 5000);
    for (size_t i = 0; i < sizeof(s_all) / sizeof(s_all[0]); i++) {
        int wanted = argc <= 4;
        for (int k = 4; k < argc; k++) wanted |= strcmp(argv[k], s_all[i].name) == 0;
        if (!wanted) continue;
        fprintf(s_out, "%s", s_all[i].name);
        fflush(s_out);
        const uint64_t t = cycles();
        pid_t p = fork();
        if (p == 0) {
            setpgid(0, 0);
            signal(SIGALRM, too_slow);
            syscall(SYS_alarm, 40); /* musl uses setitimer for alarm(), which MyOS does not have */
            s_all[i].run();
            _exit(0);
        }
        int st = 0;
        const int waited = p > 0 && waitpid(p, &st, 0) == p;
        if (waited && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) st = 0; /* see too_slow */
        if (!waited || st != 0) {
            fseek(s_out, 0, SEEK_END);
            fprintf(s_out, " error ended with status 0x%x\n", p < 0 ? -1 : st);
        }
        fseek(s_out, 0, SEEK_END); /* the child wrote through its own copy of the stream */
        printf("BENCH %s %llu\n", s_all[i].name, (unsigned long long)((cycles() - t) / 3000000));
        fflush(stdout);
    }
    fclose(s_out);
    sync();
    printf("BENCH-DONE\n");
    return 0;
}
