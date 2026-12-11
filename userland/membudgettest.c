#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../libmyos/include/agent.h"

#define PAGE 4096
#define SURVIVED 90
#define BROKEN_SETUP 91
#define SYS_AGENT_CREATE 1002
#define SYS_AGENT_ATTACH 1003
#define SYS_AGENT_KILL 1004
#define SYS_AGENT_INFO 1007

static uint8_t buf[PAGE];
static unsigned char stacks[8][32768] __attribute__((aligned(PAGE)));

static long agent_call(long nr, long a, long b, long c) {
    long result;
    asm volatile ("syscall" : "=a"(result) : "a"(nr), "D"(a), "S"(b), "d"(c)
                  : "rcx", "r11", "memory");
    return result;
}

static void die(const char* name, const char* detail, int value) {
    printf("MEM_BUDGET_FAIL %s %s value=%d\n", name, detail, value);
    exit(1);
}

static int reclaimable_error(int err) {
    return err == ENOMEM || err == EDQUOT || err == ENOSPC;
}

static void touch(volatile uint8_t* base, size_t pages) {
    for (size_t i = 0; i < pages; ++i) base[i * PAGE] = (uint8_t)i;
}

static void* reserve(size_t pages, int shared) {
    return mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE,
                MAP_ANONYMOUS | (shared ? MAP_SHARED : MAP_PRIVATE), -1, 0);
}

static int demand(void) {
    void* maps[4];
    for (size_t i = 0; i < 4; ++i) {
        maps[i] = reserve(28, 0);
        if (maps[i] == MAP_FAILED) return BROKEN_SETUP;
    }
    for (size_t i = 0; i < 4; ++i) touch(maps[i], 28);
    return SURVIVED;
}

__attribute__((noinline)) static unsigned recurse(unsigned depth) {
    volatile unsigned char page[PAGE];
    page[0] = (unsigned char)depth;
    page[PAGE - 1] = (unsigned char)(depth >> 1);
    unsigned next = depth ? recurse(depth - 1) : 0;
    return next + page[0] + page[PAGE - 1];
}

static int stack_growth(void) {
    return recurse(150) > 0 ? SURVIVED : BROKEN_SETUP;
}

static int cow(void) {
    uint8_t* pages = reserve(48, 0);
    if (pages == MAP_FAILED) return BROKEN_SETUP;
    touch(pages, 48);
    pid_t child = fork();
    if (child < 0) return BROKEN_SETUP;
    if (!child) {
        touch(pages, 48);
        _exit(SURVIVED);
    }
    int status;
    if (waitpid(child, &status, 0) != child) return BROKEN_SETUP;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 139) ||
           (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV) ? 0 : SURVIVED;
}

static int shared_anon(void) {
    for (int i = 0; i < 8; ++i) {
        void* p = reserve(16, 1);
        if (p == MAP_FAILED) return i > 0 && reclaimable_error(errno) ? 0 : BROKEN_SETUP;
        touch(p, 16);
    }
    return SURVIVED;
}

static int tables(void) {
    for (unsigned i = 0; i < 40; ++i) {
        void* address = (void*)(uintptr_t)(0x10000000000ULL + i * 0x40000000ULL);
        void* page = mmap(address, PAGE, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (page != address) return BROKEN_SETUP;
        touch(page, 1);
    }
    return SURVIVED;
}

static void* hold_thread(void* ignored) {
    (void)ignored;
    for (;;) pause();
    return NULL;
}

static int thread_stacks(void) {
    pthread_attr_t attrs;
    if (pthread_attr_init(&attrs)) return BROKEN_SETUP;
    for (unsigned i = 0; i < 8; ++i) {
        if (pthread_attr_setstack(&attrs, stacks[i], sizeof(stacks[i]))) return BROKEN_SETUP;
        pthread_t thread;
        int error = pthread_create(&thread, &attrs, hold_thread, NULL);
        if (error) return i > 0 && (reclaimable_error(error) || error == EAGAIN) ? 0 : BROKEN_SETUP;
    }
    return SURVIVED;
}

static int pipes(void) {
    for (int i = 0; i < 48; ++i) {
        int fds[2];
        if (pipe(fds) != 0) return i > 0 && reclaimable_error(errno) ? 0 : BROKEN_SETUP;
        if (write(fds[1], buf, sizeof(buf)) != sizeof(buf)) return BROKEN_SETUP;
    }
    return SURVIVED;
}

static int sockets(void) {
    for (int i = 0; i < 8; ++i) {
        int fds[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            return i > 0 && reclaimable_error(errno) ? 0 : BROKEN_SETUP;
        }
        for (int j = 0; j < 16; ++j) {
            if (send(fds[1], buf, sizeof(buf), MSG_DONTWAIT) != sizeof(buf)) return BROKEN_SETUP;
        }
    }
    return SURVIVED;
}

static int tmpfs_fill(const char* path) {
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return BROKEN_SETUP;
    for (int i = 0; i < 4096; ++i) {
        if (write(fd, buf, sizeof(buf)) != sizeof(buf)) {
            return i > 0 && errno == EDQUOT ? 0 : BROKEN_SETUP;
        }
    }
    return SURVIVED;
}

static int shm(void) { return tmpfs_fill("/dev/shm/membudgettest"); }
static int runfs(void) { return tmpfs_fill("/run/membudgettest"); }

static const struct {
    const char* name;
    int (*run)(void);
    uint32_t limit;
    int fault;
    const char* audit;
} cases[] = {
    {"demand", demand, 80, 1, "memory: demand page"},
    {"stack", stack_growth, 80, 1, "memory: user stack growth"},
    {"cow", cow, 88, 0, "memory: COW copy"},
    {"shared", shared_anon, 80, 0, "mem limit exceeded at allocation request"},
    {"tables", tables, 80, 1, "memory: page-table level"},
    {"threads", thread_stacks, 80, 0, "memory: kernel stack"},
    {"pipe", pipes, 24, 0, "memory: pipe buffer"},
    {"socket", sockets, 80, 0, "memory: UNIX socket ring"},
    {"shm", shm, 0, 0, "memory: tmpfs quota"},
    {"run", runfs, 0, 0, "memory: tmpfs quota"},
};

static int make_agent(const char* name, uint32_t limit) {
    agent_caps_t caps = {.mask = CAP_FS_READ | CAP_FS_WRITE, .num_fs_read = 2, .num_fs_write = 2};
    strcpy(caps.fs_read[0].prefix, "/dev/shm");
    strcpy(caps.fs_read[1].prefix, "/run");
    strcpy(caps.fs_write[0].prefix, "/dev/shm");
    strcpy(caps.fs_write[1].prefix, "/run");
    agent_budget_t budget = {.max_mem_pages = limit, .max_threads = 16, .max_procs = 8};
    return agent_call(SYS_AGENT_CREATE, (long)name, (long)&caps, (long)&budget);
}

static int read_usage(int aid) {
    agent_info_t info;
    if (agent_call(SYS_AGENT_INFO, aid, (long)&info, 0) != 0) return -1;
    return (int)info.usage.mem_pages;
}

static int audit_has(const char* detail, int aid) {
    FILE* file = fopen("/proc/agents/log", "r");
    if (!file) return 0;
    char row[512];
    char tag[32];
    snprintf(tag, sizeof(tag), " id=%d ", aid);
    int seen = 0;
    while (fgets(row, sizeof(row), file)) {
        if (strstr(row, tag) && strstr(row, "BUDGET_EXCEEDED") && strstr(row, detail)) seen = 1;
    }
    fclose(file);
    return seen;
}

int main(int argc, char** argv) {
    memset(buf, 0x34, sizeof(buf));
    for (unsigned i = 0; i < 8; ++i) touch(stacks[i], sizeof(stacks[i]) / PAGE);
    unsigned ran = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char* name = cases[i].name;
        if (argc == 2 && strcmp(argv[1], name)) continue;
        int aid = make_agent(name, cases[i].limit);
        int peer = make_agent("memory-peer", 64);
        if (aid <= 0 || peer <= 0) die(name, "create", aid);
        pid_t child = fork();
        if (child < 0) die(name, "fork", errno);
        if (child == 0) {
            if (agent_call(SYS_AGENT_ATTACH, aid, 0, 0) != 0) _exit(BROKEN_SETUP);
            _exit(cases[i].run());
        }
        pid_t check = fork();
        if (check < 0) die(name, "peer fork", errno);
        if (check == 0) {
            if (agent_call(SYS_AGENT_ATTACH, peer, 0, 0) != 0) _exit(BROKEN_SETUP);
            void* page = reserve(1, 0);
            if (page == MAP_FAILED) _exit(BROKEN_SETUP);
            touch(page, 1);
            _exit(0);
        }
        int status;
        if (waitpid(check, &status, 0) != check || status != 0) die(name, "peer", status);
        if (waitpid(child, &status, 0) != child) die(name, "wait", errno);
        if (cases[i].fault) {
            if (!((WIFEXITED(status) && WEXITSTATUS(status) == 139) ||
                  (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV))) die(name, "fault status", status);
        } else if (status != 0) {
            die(name, "worker status", status);
        }
        if (!audit_has(cases[i].audit, aid)) die(name, "missing budget audit", aid);
        const char* path = cases[i].run == shm ? "/dev/shm/membudgettest" :
                           cases[i].run == runfs ? "/run/membudgettest" : NULL;
        int fd = -1;
        volatile uint8_t* shared = NULL;
        if (path) {
            if (read_usage(aid) <= 0) die(name, "named file lost its charge before kill", aid);
            fd = open(path, O_RDONLY);
            if (fd < 0) die(name, "open named tmpfs file", errno);
            shared = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
            if (shared == MAP_FAILED || *shared != 0x34) die(name, "map named tmpfs file", errno);
        }
        agent_call(SYS_AGENT_KILL, aid, 0, 0);
        agent_call(SYS_AGENT_KILL, peer, 0, 0);
        int remaining = read_usage(aid);
        if (remaining != 0) die(name, "pages after kill", remaining);
        if (path) {
            uint8_t first = 0xff;
            if (*shared != 0 || read(fd, &first, 1) != 1 || first != 0 ||
                munmap((void*)shared, PAGE) || close(fd) || unlink(path)) {
                die(name, "tmpfs was not reclaimed", errno);
            }
        }
        printf("MEM_BUDGET_PASS %s status=%d peer=0 pages_after_kill=%d audit=%s\n",
               name, status, remaining, cases[i].audit);
        ran++;
    }
    if (!ran) die("unknown", "test", argc);
    printf("MEM_BUDGET_ALL_PASSED count=%u\n", ran);
    return 0;
}
