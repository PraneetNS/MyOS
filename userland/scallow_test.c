#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include "../libmyos/include/agent.h"

#define NR_REBOOT 169
#define NR_AGENT_CREATE 1002
#define NR_AGENT_ATTACH 1003
#define NR_AGENT_KILL   1004

#define agent_create(n, c, b) ((int)syscall(NR_AGENT_CREATE, (n), (c), (b)))
#define agent_attach(id)      ((int)syscall(NR_AGENT_ATTACH, (long)(id)))
#define agent_kill(id)        ((int)syscall(NR_AGENT_KILL, (long)(id)))

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("[scallow_test] PASS: %s\n", msg); } \
    else { g_fail++; printf("[scallow_test] FAIL: %s\n", msg); } \
} while (0)

static int check_caps_profile(int aid, const char* expected) {
    char path[64], buf[1024];
    snprintf(path, sizeof(path), "/proc/agents/%d/caps", aid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    char needle[64];
    snprintf(needle, sizeof(needle), "SyscallProfile:\t%s", expected);
    return strstr(buf, needle) != NULL;
}

static uint32_t read_max_audit_seq(void) {
    int fd = open("/proc/agents/log", O_RDONLY);
    if (fd < 0) return 0;
    static char buf[65536];
    ssize_t tot = 0;
    while (tot < (ssize_t)sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + tot, sizeof(buf) - 1 - tot);
        if (n <= 0) break;
        tot += n;
    }
    close(fd);
    buf[tot] = '\0';
    uint32_t max_seq = 0;
    char* p = buf;
    while ((p = strstr(p, "ENTRY seq=")) != NULL) {
        uint32_t s = (uint32_t)strtoul(p + 10, NULL, 10);
        if (s > max_seq) max_seq = s;
        p += 10;
    }
    return max_seq;
}

static uint32_t count_denied_since(uint32_t min_seq) {
    int fd = open("/proc/agents/log", O_RDONLY);
    if (fd < 0) return 0;
    static char buf[65536];
    ssize_t tot = 0;
    while (tot < (ssize_t)sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + tot, sizeof(buf) - 1 - tot);
        if (n <= 0) break;
        tot += n;
    }
    close(fd);
    buf[tot] = '\0';
    uint32_t cnt = 0;
    char* p = buf;
    while ((p = strstr(p, "ENTRY seq=")) != NULL) {
        uint32_t s = (uint32_t)strtoul(p + 10, NULL, 10);
        char* nl = strchr(p, '\n');
        if (s > min_seq) {
            if (nl) *nl = '\0';
            if (strstr(p, "type=2(DENIED)") != NULL) cnt++;
            if (nl) *nl = '\n';
        }
        p = nl ? (nl + 1) : (p + 10);
    }
    return cnt;
}

static agent_caps_t base_caps(uint32_t profile) {
    agent_caps_t c;
    memset(&c, 0, sizeof(c));
    c.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC | CAP_SPAWN | CAP_NET_RAW_INET | CAP_SOCKET_CONNECT;
    c.num_fs_read = 2;
    strcpy(c.fs_read[0].prefix, "/tmp");
    strcpy(c.fs_read[1].prefix, "/bin");
    c.num_fs_write = 1;
    strcpy(c.fs_write[0].prefix, "/tmp");
    c.num_exec = 1;
    strcpy(c.exec[0].prefix, "/bin");
    c.num_connect = 1;
    strcpy(c.connect[0].prefix, "/tmp");
    c.syscall_profile = profile;
    return c;
}

static agent_budget_t base_budget(void) {
    agent_budget_t b;
    memset(&b, 0, sizeof(b));
    b.max_procs = 8;
    b.max_threads = 16;
    b.max_mem_pages = 512;
    return b;
}

int main(void) {
    printf("=== MyOS Per-Agent Syscall Allowlist Profile Suite ===\n");
    mkdir("/tmp/scallow", 0755);
    int sfd = open("/tmp/scallow/ro.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (sfd >= 0) { write(sfd, "hello\n", 6); close(sfd); }

    /* 1. standard profile */
    {
        agent_caps_t c = base_caps(AGENT_SC_PROFILE_STANDARD);
        agent_budget_t b = base_budget();
        int aid = agent_create("sc_std", &c, &b);
        CHECK(aid > 0 && check_caps_profile(aid, "standard"), "standard: /proc/agents/<id>/caps reports SyscallProfile: standard");
        uint32_t s0 = read_max_audit_seq();
        pid_t p = fork();
        if (p == 0) {
            if (agent_attach(aid) != 0) _exit(10);
            int bad = 0;
            /* Allowed: RW file + AF_INET socket */
            int wfd = open("/tmp/scallow/std.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (wfd < 0) bad |= 1; else { write(wfd, "ok", 2); close(wfd); unlink("/tmp/scallow/std.txt"); }
            int sk = socket(AF_INET, SOCK_DGRAM, 0);
            if (sk < 0) bad |= 2; else close(sk);
            /* Denied: reboot & SYS_AGENT_ATTACH */
            errno = 0;
            long rr = syscall(NR_REBOOT, 0xfee1deadU, 0x28121969U, 0);
            if (rr != -1 || errno != EPERM) bad |= 4;
            errno = 0;
            long ra = syscall(NR_AGENT_ATTACH, 1);
            if (ra != -1 || errno != EPERM) bad |= 8;
            _exit(bad);
        }
        int st = 0; waitpid(p, &st, 0);
        agent_kill(aid);
        uint32_t dn = count_denied_since(s0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && dn >= 2,
              "standard: allows normal RW+net while blocking reboot & MYOS_PRIV control with -EPERM + audit");
    }

    /* 2. readonly-research profile */
    {
        agent_caps_t c = base_caps(AGENT_SC_PROFILE_READONLY_RESEARCH);
        agent_budget_t b = base_budget();
        int aid = agent_create("sc_ro", &c, &b);
        CHECK(aid > 0 && check_caps_profile(aid, "readonly-research"), "readonly-research: /proc caps reports SyscallProfile: readonly-research");
        uint32_t s0 = read_max_audit_seq();
        pid_t p = fork();
        if (p == 0) {
            if (agent_attach(aid) != 0) _exit(10);
            int bad = 0;
            int rfd = open("/tmp/scallow/ro.txt", O_RDONLY);
            if (rfd < 0) bad |= 1; else close(rfd);
            errno = 0;
            if (open("/tmp/scallow/new.txt", O_WRONLY | O_CREAT, 0644) >= 0 || errno != EPERM) bad |= 2;
            errno = 0;
            if (unlink("/tmp/scallow/ro.txt") == 0 || errno != EPERM) bad |= 4;
            errno = 0;
            if (mkdir("/tmp/scallow/sub", 0755) == 0 || errno != EPERM) bad |= 8;
            errno = 0;
            if (socket(AF_INET, SOCK_DGRAM, 0) >= 0 || errno != EPERM) bad |= 16;
            _exit(bad);
        }
        int st = 0; waitpid(p, &st, 0);
        agent_kill(aid);
        uint32_t dn = count_denied_since(s0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && dn >= 4,
              "readonly-research: allows O_RDONLY while blocking O_WRONLY/unlink/mkdir/AF_INET with -EPERM + audit");
    }

    /* 3. no-network profile */
    {
        agent_caps_t c = base_caps(AGENT_SC_PROFILE_NO_NETWORK);
        agent_budget_t b = base_budget();
        int aid = agent_create("sc_nonet", &c, &b);
        CHECK(aid > 0 && check_caps_profile(aid, "no-network"), "no-network: /proc caps reports SyscallProfile: no-network");
        uint32_t s0 = read_max_audit_seq();
        pid_t p = fork();
        if (p == 0) {
            if (agent_attach(aid) != 0) _exit(10);
            int bad = 0;
            int wfd = open("/tmp/scallow/nn.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (wfd < 0) bad |= 1; else { close(wfd); unlink("/tmp/scallow/nn.txt"); }
            errno = 0;
            if (socket(AF_INET, SOCK_STREAM, 0) >= 0 || errno != EPERM) bad |= 2;
            errno = 0;
            if (socket(AF_INET, SOCK_DGRAM, 0) >= 0 || errno != EPERM) bad |= 4;
            _exit(bad);
        }
        int st = 0; waitpid(p, &st, 0);
        agent_kill(aid);
        uint32_t dn = count_denied_since(s0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && dn >= 2,
              "no-network: allows FS RW while blocking AF_INET stream/dgram even with CAP_NET_RAW_INET");
    }

    /* 4. no-exec profile */
    {
        agent_caps_t c = base_caps(AGENT_SC_PROFILE_NO_EXEC);
        agent_budget_t b = base_budget();
        int aid = agent_create("sc_noex", &c, &b);
        CHECK(aid > 0 && check_caps_profile(aid, "no-exec"), "no-exec: /proc caps reports SyscallProfile: no-exec");
        uint32_t s0 = read_max_audit_seq();
        pid_t p = fork();
        if (p == 0) {
            if (agent_attach(aid) != 0) _exit(10);
            int bad = 0;
            char* argv[] = { "/bin/hello.elf", NULL };
            char* envp[] = { NULL };
            errno = 0;
            execve("/bin/hello.elf", argv, envp);
            if (errno != EPERM) bad |= 1;
            _exit(bad);
        }
        int st = 0; waitpid(p, &st, 0);
        agent_kill(aid);
        uint32_t dn = count_denied_since(s0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && dn >= 1,
              "no-exec: blocks execve('/bin/hello.elf') with -EPERM + audit even with CAP_EXEC");
    }

    /* 5. strict profile: allows minimal RO/mem/exit, KILLS process (SIGKILL) on disallowed syscall */
    {
        agent_caps_t c = base_caps(AGENT_SC_PROFILE_STRICT);
        agent_budget_t b = base_budget();
        int aid = agent_create("sc_strict", &c, &b);
        CHECK(aid > 0 && check_caps_profile(aid, "strict"), "strict: /proc caps reports SyscallProfile: strict");
        uint32_t s0 = read_max_audit_seq();

        pid_t p1 = fork();
        if (p1 == 0) {
            if (agent_attach(aid) != 0) _exit(10);
            char tmp[16];
            int rfd = open("/tmp/scallow/ro.txt", O_RDONLY);
            if (rfd < 0) _exit(11);
            ssize_t nr = read(rfd, tmp, 6);
            close(rfd);
            void* m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) _exit(12);
            munmap(m, 4096);
            _exit(nr == 6 ? 0 : 13);
        }
        int st1 = 0; waitpid(p1, &st1, 0);
        CHECK(WIFEXITED(st1) && WEXITSTATUS(st1) == 0, "strict: minimal read/mmap/munmap/exit works cleanly");

        pid_t p2 = fork();
        if (p2 == 0) {
            if (agent_attach(aid) != 0) _exit(10);
            unlink("/tmp/scallow/ro.txt"); /* disallowed -> SIGKILL! */
            _exit(99);
        }
        int st2 = 0; waitpid(p2, &st2, 0);
        agent_kill(aid);
        uint32_t dn = count_denied_since(s0);
        CHECK(WIFSIGNALED(st2) && WTERMSIG(st2) == SIGKILL && dn >= 1,
              "strict: violation kills process immediately with SIGKILL + audit entry");
    }

    /* 6. Narrowing-only delegation checks */
    {
        agent_caps_t pc = base_caps(AGENT_SC_PROFILE_NO_NETWORK);
        agent_budget_t pb = base_budget();
        int pid_net = agent_create("par_nonet", &pc, &pb);
        agent_caps_t rc = base_caps(AGENT_SC_PROFILE_READONLY_RESEARCH);
        int pid_ro = agent_create("par_ro", &rc, &pb);
        agent_caps_t ec = base_caps(AGENT_SC_PROFILE_NO_EXEC);
        int pid_ex = agent_create("par_noex", &ec, &pb);

        int ok_nonet = 0, ok_ro = 0, ok_ex = 0;

        pid_t p = fork();
        if (p == 0 && pid_net > 0) {
            agent_attach(pid_net);
            int bad = 0;
            agent_caps_t ch = base_caps(AGENT_SC_PROFILE_STANDARD);
            if (agent_create("w_std", &ch, &pb) >= 0) bad |= 1;
            ch = base_caps(AGENT_SC_PROFILE_NO_EXEC);
            if (agent_create("w_ex", &ch, &pb) >= 0) bad |= 2;
            ch = base_caps(AGENT_SC_PROFILE_READONLY_RESEARCH);
            int c1 = agent_create("n_ro", &ch, &pb);
            if (c1 <= 0) bad |= 4;
            ch = base_caps(AGENT_SC_PROFILE_STRICT);
            int c2 = agent_create("n_str", &ch, &pb);
            if (c2 <= 0) bad |= 8;
            _exit(bad);
        }
        int st = 0; waitpid(p, &st, 0);
        ok_nonet = (WIFEXITED(st) && WEXITSTATUS(st) == 0);

        p = fork();
        if (p == 0 && pid_ro > 0) {
            agent_attach(pid_ro);
            int bad = 0;
            agent_caps_t ch = base_caps(AGENT_SC_PROFILE_NO_NETWORK);
            if (agent_create("w_nn", &ch, &pb) >= 0) bad |= 1;
            ch = base_caps(AGENT_SC_PROFILE_STANDARD);
            if (agent_create("w_std2", &ch, &pb) >= 0) bad |= 2;
            ch = base_caps(AGENT_SC_PROFILE_STRICT);
            if (agent_create("n_str2", &ch, &pb) <= 0) bad |= 4;
            _exit(bad);
        }
        waitpid(p, &st, 0);
        ok_ro = (WIFEXITED(st) && WEXITSTATUS(st) == 0);

        p = fork();
        if (p == 0 && pid_ex > 0) {
            agent_attach(pid_ex);
            int bad = 0;
            agent_caps_t ch = base_caps(AGENT_SC_PROFILE_NO_NETWORK);
            if (agent_create("w_nn2", &ch, &pb) >= 0) bad |= 1;
            ch = base_caps(AGENT_SC_PROFILE_STRICT);
            if (agent_create("n_str3", &ch, &pb) <= 0) bad |= 2;
            _exit(bad);
        }
        waitpid(p, &st, 0);
        ok_ex = (WIFEXITED(st) && WEXITSTATUS(st) == 0);

        agent_kill(pid_net);
        agent_kill(pid_ro);
        agent_kill(pid_ex);
        CHECK(ok_nonet && ok_ro && ok_ex, "delegation narrowing: children can only narrow profile, never widen");
    }

    unlink("/tmp/scallow/ro.txt");
    rmdir("/tmp/scallow");

    printf("=== SCALLOW TEST: %d passed, %d failed ===\n", g_pass, g_fail);
    if (g_fail == 0) printf("ALL SYSCALL ALLOWLIST TESTS PASSED!\n");
    return g_fail ? 1 : 0;
}
