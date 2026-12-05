#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>

#define MYOS_NR_AGENT_CREATE    1002
#define MYOS_NR_AGENT_ATTACH    1003
#define MYOS_NR_AGENT_KILL      1004
#define MYOS_NR_AGENT_INFO      1007
#define MYOS_NR_KILLSWITCH      1014

#define CAP_FS_READ  (1U << 0)
#define CAP_FS_WRITE (1U << 1)
#define CAP_SPAWN    (1U << 5)

typedef struct { char prefix[64]; } path_rule_t;
typedef struct {
    uint32_t mask;
    char principal[32];
    uint32_t num_fs_read;       path_rule_t fs_read[8];
    uint32_t num_fs_write;      path_rule_t fs_write[8];
    uint32_t num_exec;          path_rule_t exec[8];
    uint32_t num_connect;       path_rule_t connect[8];
    uint32_t num_bus_call;      path_rule_t bus_call[8];
    uint32_t num_bus_provide;   path_rule_t bus_provide[8];
    uint32_t num_window_observe;path_rule_t window_observe[8];
    uint32_t num_window_act;    path_rule_t window_act[8];
    uint32_t num_mem_read;      path_rule_t mem_read[8];
    uint32_t num_mem_write;     path_rule_t mem_write[8];
    uint32_t num_net_http;      path_rule_t net_http[8];
    uint32_t model_backends;
    uint32_t syscall_profile;
} myos_agent_caps_t;

typedef struct {
    uint32_t max_cpu_ticks;
    uint32_t max_mem_pages;
    uint32_t max_procs;
    uint32_t max_threads;
    uint32_t max_tokens;
    uint32_t max_net_bytes;
    uint32_t max_open_fds;
    uint32_t max_epoll_watches;
    uint32_t max_eventfds;
    uint32_t max_timerfds;
    uint32_t max_signalfds;
} myos_agent_budget_t;

typedef struct {
    uint32_t cpu_ticks;
    uint32_t mem_pages;
    uint32_t procs_count;
    uint32_t threads_count;
    uint32_t tokens_used;
    uint32_t net_bytes_used;
    uint32_t open_fds_count;
    uint32_t epoll_watches_count;
    uint32_t eventfds_count;
    uint32_t timerfds_count;
    uint32_t signalfds_count;
} myos_agent_usage_t;

typedef struct {
    int id;
    char name[32];
    char principal[32];
    int owner_pid;
    int parent_agent_id;
    int state;
    myos_agent_caps_t caps;
    myos_agent_budget_t budget;
    myos_agent_usage_t usage;
} myos_agent_info_t;

static long sc3(long nr, long a1, long a2, long a3) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("[PASS] %s\n", msg); g_pass++; } \
    else { printf("[FAIL] %s (errno=%d)\n", msg, errno); g_fail++; } \
} while (0)

static void hammer_fat_and_disk(const char* path, volatile int* counter) {
    char buf[4096];
    memset(buf, 0x5A, sizeof(buf));
    for (int it = 0; ; it++) {
        int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd >= 0) {
            write(fd, buf, sizeof(buf));
            close(fd);
        }
        if ((it & 7) == 0) sync();
        if (counter) (*counter)++;
    }
}

static void test_sigkill_during_kmutex_and_io(void) {
    pid_t kids[3];
    for (int i = 0; i < 3; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            char p[64];
            snprintf(p, sizeof(p), "/tmp/unint_sk_%d.dat", i);
            hammer_fat_and_disk(p, NULL);
            _exit(0);
        }
    }
    usleep(80000);
    long t0 = now_ms();
    for (int i = 0; i < 3; i++) kill(kids[i], SIGKILL);
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        int st = 0;
        if (waitpid(kids[i], &st, 0) != kids[i] || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) ok = 0;
        char p[64];
        snprintf(p, sizeof(p), "/tmp/unint_sk_%d.dat", i);
        unlink(p);
    }
    long dt = now_ms() - t0;
    printf("  [unint] SIGKILL 3 contended FAT/IO workers completed in %ld ms\n", dt);
    CHECK(ok && dt < 2000, "SIGKILL terminates processes contending on kmutex_lock/scheduler_wait_until");
}

static void test_agent_kill_during_kmutex_and_io(void) {
    myos_agent_caps_t caps;
    myos_agent_budget_t bud;
    memset(&caps, 0, sizeof(caps));
    memset(&bud, 0, sizeof(bud));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_SPAWN;
    strcpy(caps.fs_read[caps.num_fs_read++].prefix, "/tmp");
    strcpy(caps.fs_write[caps.num_fs_write++].prefix, "/tmp");
    int aid = (int)sc3(MYOS_NR_AGENT_CREATE, (long)"unint_kill_ag", (long)&caps, (long)&bud);
    pid_t kids[2];
    for (int i = 0; i < 2; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
            char p[64];
            snprintf(p, sizeof(p), "/tmp/unint_ak_%d.dat", i);
            hammer_fat_and_disk(p, NULL);
            _exit(0);
        }
    }
    usleep(80000);
    long t0 = now_ms();
    long kr = sc3(MYOS_NR_AGENT_KILL, aid, 0, 0);
    int ok = (aid > 0 && kr == 0);
    for (int i = 0; i < 2; i++) {
        int st = 0;
        if (waitpid(kids[i], &st, 0) != kids[i]) ok = 0;
        char p[64];
        snprintf(p, sizeof(p), "/tmp/unint_ak_%d.dat", i);
        unlink(p);
    }
    long dt = now_ms() - t0;
    printf("  [unint] agent_kill 2 contended workers completed in %ld ms\n", dt);
    CHECK(ok && dt < 2000, "agent_kill terminates workers contending on kmutex_lock/scheduler_wait_until");
}

static void* eg_worker(void* arg) {
    int id = (int)(intptr_t)arg;
    char p[64];
    snprintf(p, sizeof(p), "/tmp/unint_eg_%d.dat", id);
    hammer_fat_and_disk(p, NULL);
    return NULL;
}

static void test_exit_group_from_sibling_thread(void) {
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t[2];
        for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, eg_worker, (void*)(intptr_t)i);
        usleep(60000);
        syscall(SYS_exit_group, 42);
        _exit(99);
    }
    long t0 = now_ms();
    int st = 0;
    pid_t got = waitpid(pid, &st, 0);
    long dt = now_ms() - t0;
    unlink("/tmp/unint_eg_0.dat");
    unlink("/tmp/unint_eg_1.dat");
    printf("  [unint] exit_group with 2 contended worker threads exited in %ld ms\n", dt);
    CHECK(got == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42 && dt < 2000,
          "exit_group from sibling thread cleanly terminates threads in kmutex_lock/scheduler_wait_until");
}

static int read_ks_cnt(void) {
    int val = -1;
    FILE* f = fopen("/tmp/unint_ks_cnt.txt", "r");
    if (f) {
        if (fscanf(f, "%d", &val) != 1) val = -1;
        fclose(f);
    }
    return val;
}

static void test_killswitch_freeze_no_deadlock(void) {
    /* Use /tmp file counter so parent & child share without requiring MAP_SHARED */
    unlink("/tmp/unint_ks_cnt.txt");
    unlink("/tmp/unint_ks_tmp.txt");
    myos_agent_caps_t caps;
    myos_agent_budget_t bud;
    memset(&caps, 0, sizeof(caps));
    memset(&bud, 0, sizeof(bud));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE;
    strcpy(caps.fs_read[caps.num_fs_read++].prefix, "/tmp");
    strcpy(caps.fs_write[caps.num_fs_write++].prefix, "/tmp");
    int aid = (int)sc3(MYOS_NR_AGENT_CREATE, (long)"unint_ks_ag", (long)&caps, (long)&bud);
    pid_t pid = fork();
    if (pid == 0) {
        sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
        for (int i = 0; ; i++) {
            int fd = open("/tmp/unint_ks_tmp.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
            if (fd >= 0) {
                char b[32];
                int n = snprintf(b, sizeof(b), "%d\n", i);
                write(fd, b, n);
                close(fd);
                rename("/tmp/unint_ks_tmp.txt", "/tmp/unint_ks_cnt.txt");
            }
            if ((i & 3) == 0) sync();
        }
    }
    /* Wait until agent has definitely started running and produced initial count */
    for (int w = 0; w < 100; w++) {
        if (read_ks_cnt() >= 1) break;
        usleep(10000);
    }
    usleep(40000);
    /* Engage killswitch while agent is hammering tmpfs/sync/virtio-blk */
    sc3(MYOS_NR_KILLSWITCH, 1, 0, 0);
    usleep(40000);
    /* Verify host can still perform FAT16 I/O with ZERO deadlock on fat_mutex/bcache_mutex! */
    int hfd = open("/tmp/unint_host_probe.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
    int host_io_ok = 0;
    if (hfd >= 0) {
        if (write(hfd, "HOST_OK", 7) == 7) host_io_ok = 1;
        close(hfd);
        unlink("/tmp/unint_host_probe.txt");
    }
    /* Read agent counter twice across 100ms while killswitch is ON -> must stay frozen */
    int c1 = read_ks_cnt();
    usleep(120000);
    int c2 = read_ks_cnt();
    /* Resume killswitch (arg1=1 toggles off) and verify agent resumes */
    sc3(MYOS_NR_KILLSWITCH, 1, 0, 0);
    usleep(120000);
    int c3 = read_ks_cnt();
    sc3(MYOS_NR_AGENT_KILL, aid, 0, 0);
    waitpid(pid, NULL, 0);
    CHECK(sc3(1006 /* SYS_AGENT_RESUME */, aid, 0, 0) < 0,
          "killed agent cannot be resumed via SYS_AGENT_RESUME");
    unlink("/tmp/unint_ks_cnt.txt");
    unlink("/tmp/unint_ks_tmp.txt");
    printf("  [unint] killswitch freeze counters: c1=%d c2=%d (frozen) c3=%d (resumed), host_io=%d\n", c1, c2, c3, host_io_ok);
    CHECK(host_io_ok && c1 >= 0 && c1 == c2 && c3 > c2,
          "killswitch freezes agent without deadlocking global FAT/bcache mutexes, then resumes cleanly");
}

static void test_cpu_budget_suspension_no_deadlock(void) {
    myos_agent_caps_t caps;
    myos_agent_budget_t bud;
    memset(&caps, 0, sizeof(caps));
    memset(&bud, 0, sizeof(bud));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE;
    strcpy(caps.fs_read[caps.num_fs_read++].prefix, "/tmp");
    strcpy(caps.fs_write[caps.num_fs_write++].prefix, "/tmp");
    bud.max_cpu_ticks = 6;
    int aid = (int)sc3(MYOS_NR_AGENT_CREATE, (long)"unint_bud_ag", (long)&caps, (long)&bud);
    pid_t pid = fork();
    if (pid == 0) {
        sc3(MYOS_NR_AGENT_ATTACH, aid, 0, 0);
        for (int i = 0; ; i++) {
            int fd = open("/tmp/unint_bud.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
            if (fd >= 0) { write(fd, "B", 1); close(fd); }
            for (volatile int k = 0; k < 500000; k++) {}
        }
    }
    myos_agent_info_t info;
    int suspended = 0;
    for (int tries = 0; tries < 120; tries++) {
        usleep(30000);
        memset(&info, 0, sizeof(info));
        if (sc3(MYOS_NR_AGENT_INFO, aid, (long)&info, 0) == 0 && info.state == 2) {
            suspended = 1;
            break;
        }
    }
    /* Verify host FAT16 I/O works with ZERO deadlock while agent is suspended */
    int hfd = open("/tmp/unint_bud_host.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
    int host_ok = (hfd >= 0 && write(hfd, "OK", 2) == 2);
    if (hfd >= 0) close(hfd);
    unlink("/tmp/unint_bud_host.txt");
    sc3(MYOS_NR_AGENT_KILL, aid, 0, 0);
    waitpid(pid, NULL, 0);
    unlink("/tmp/unint_bud.txt");
    CHECK(suspended && host_ok, "CPU budget suspension freezes contended FS agent without deadlocking host I/O");
}

static void test_kmutex_hold_times_bounded(void) {
    int fd = open("/proc/kmutex", O_RDONLY);
    char buf[2048];
    ssize_t n = (fd >= 0) ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0) close(fd);
    int ok = 0;
    if (n > 0) {
        buf[n] = '\0';
        printf("--- /proc/kmutex ---\n%s--------------------\n", buf);
        ok = (strstr(buf, "uninterruptible_sites: kmutex_lock scheduler_wait_until") != NULL);
        /* Verify every mutex row has locked=0 and warnings=0 */
        char* line = buf;
        while (line && *line) {
            char* nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            char name[64];
            unsigned locked = 9, owner = 0, acqs = 0, cont = 0, max_ms = 0, warns = 9;
            if (sscanf(line, "%63s\t%u\t%u\t%u\t%u\t%u\t%u", name, &locked, &owner, &acqs, &cont, &max_ms, &warns) == 7) {
                if (locked != 0 || warns != 0) {
                    printf("  [ERR] mutex %s locked=%u max_ms=%u warnings=%u\n", name, locked, max_ms, warns);
                    ok = 0;
                }
            }
            line = nl ? (nl + 1) : NULL;
        }
    }
    CHECK(ok, "/proc/kmutex reports all mutexes unlocked with bounded hold times (0 warnings)");
}

int main(void) {
    printf("=== MyOS Uninterruptible Wait & Bounded kmutex Test Suite ===\n");
    test_sigkill_during_kmutex_and_io();
    test_agent_kill_during_kmutex_and_io();
    test_exit_group_from_sibling_thread();
    test_killswitch_freeze_no_deadlock();
    test_cpu_budget_suspension_no_deadlock();
    test_kmutex_hold_times_bounded();
    printf("=== UNINT TEST: %d passed, %d failed ===\n", g_pass, g_fail);
    if (g_fail == 0) printf("ALL UNINTERRUPTIBLE WAIT TESTS PASSED!\n");
    return g_fail ? 1 : 0;
}
