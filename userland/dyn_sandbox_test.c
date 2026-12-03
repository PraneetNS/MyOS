#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include "../libmyos/include/agent.h"

#define MYOS_NR_AGENT_CREATE 1002
#define MYOS_NR_AGENT_ATTACH 1003
#define MYOS_NR_AGENT_KILL   1004

static inline long myos_sc3(long nr, long a1, long a2, long a3) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("[dyn_sandbox_test] PASS: %s\n", msg); } \
    else { g_fail++; printf("[dyn_sandbox_test] FAIL: %s\n", msg); } \
} while (0)

static int copy_file(const char* src, const char* dst) {
    int sfd = open(src, O_RDONLY);
    if (sfd < 0) return -1;
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (dfd < 0) { close(sfd); return -1; }
    char buf[4096];
    ssize_t n;
    while ((n = read(sfd, buf, sizeof(buf))) > 0) {
        write(dfd, buf, (size_t)n);
    }
    close(sfd);
    close(dfd);
    return 0;
}

static int count_audit_denied(void) {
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
    while ((p = strstr(p, "type=2(DENIED)")) != NULL) { cnt++; p += 14; }
    return cnt;
}

static int run_capture(int agent_id, const char* prog, char* const argv[], char* const envp[],
                       char* out_buf, size_t out_sz, int* out_status) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[1]);
        if (agent_id > 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, agent_id, 0, 0);
        }
        execve(prog, argv, envp);
        _exit(100 + errno);
    }
    close(pfd[1]);
    size_t tot = 0;
    while (tot + 1 < out_sz) {
        ssize_t n = read(pfd[0], out_buf + tot, out_sz - 1 - tot);
        if (n <= 0) break;
        tot += (size_t)n;
    }
    out_buf[tot] = '\0';
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (out_status) *out_status = st;
    return 0;
}

int main(void) {
    printf("=== [dyn_sandbox_test] Stage B.1 Dynamic-Linking Sandbox & Hardening Suite ===\n");

    /* Prepare test directories & copies */
    mkdir("/tmp/dynsb", 0755);
    mkdir("/tmp/noexec_so", 0755);
    mkdir("/tmp/noread_so", 0755);
    copy_file("/bin/dynsandbox", "/tmp/dynsb/dynsandbox");
    copy_file("/lib/libhello.so", "/tmp/noexec_so/libhello.so");
    copy_file("/lib/libhello.so", "/tmp/noread_so/libhello.so");

    char out[2048];
    int st = 0;

    /* 1. Unconfined baseline: LD_PRELOAD=/lib/libpreload_marker.so MUST fire */
    {
        char* argv[] = { "/bin/dynsandbox", "marker", NULL };
        char* envp[] = { "LD_PRELOAD=/lib/libpreload_marker.so", "LD_LIBRARY_PATH=/lib", NULL };
        run_capture(0, "/bin/dynsandbox", argv, envp, out, sizeof(out), &st);
        printf("[dyn_sandbox_test] unconfined LD_PRELOAD output: %s", out);
        CHECK(strstr(out, "PRELOAD_MARKER_TRIGGERED") != NULL && strstr(out, "DYNSANDBOX_MAIN_OK") != NULL,
              "unconfined LD_PRELOAD control triggered PRELOAD_MARKER_TRIGGERED");
    }

    /* Create agent A: can read /tmp/dynsb, /lib, /tmp/noexec_so; can exec /tmp/dynsb and /lib/ld-musl-x86_64.so.1 ONLY */
    agent_caps_t caps_a;
    memset(&caps_a, 0, sizeof(caps_a));
    caps_a.mask = CAP_FS_READ | CAP_EXEC;
    caps_a.num_fs_read = 3;
    strcpy(caps_a.fs_read[0].prefix, "/tmp/dynsb");
    strcpy(caps_a.fs_read[1].prefix, "/lib");
    strcpy(caps_a.fs_read[2].prefix, "/tmp/noexec_so");
    caps_a.num_exec = 2;
    strcpy(caps_a.exec[0].prefix, "/tmp/dynsb");
    strcpy(caps_a.exec[1].prefix, "/lib/ld-musl-x86_64.so.1");

    agent_budget_t bud;
    memset(&bud, 0, sizeof(bud));
    bud.max_procs = 8;
    bud.max_threads = 16;
    bud.max_mem_pages = 1024;

    int aid_a = (int)myos_sc3(MYOS_NR_AGENT_CREATE, (long)"dyn_agent_a", (long)&caps_a, (long)&bud);
    CHECK(aid_a > 0, "created dynamic-linking sandbox agent A");

    /* 2. Confined agent: LD_PRELOAD and LD_LIBRARY_PATH MUST be ignored + audit entry written */
    {
        int ab = count_audit_denied();
        char* argv[] = { "/tmp/dynsb/dynsandbox", "marker", NULL };
        char* envp[] = { "LD_PRELOAD=/lib/libpreload_marker.so", "LD_LIBRARY_PATH=/lib", NULL };
        run_capture(aid_a, "/tmp/dynsb/dynsandbox", argv, envp, out, sizeof(out), &st);
        int aa = count_audit_denied();
        printf("[dyn_sandbox_test] confined LD_PRELOAD output: %s", out);
        CHECK(strstr(out, "DYNSANDBOX_MAIN_OK") != NULL &&
              strstr(out, "PRELOAD_MARKER_TRIGGERED") == NULL &&
              strstr(out, "LD_PRELOAD=<unset>") != NULL &&
              strstr(out, "LD_LIBRARY_PATH=<unset>") != NULL &&
              aa > ab,
              "confined agent stripped LD_PRELOAD & LD_LIBRARY_PATH (marker absent + audit logged)");
    }

    /* 3a. Confined agent: dlopen of .so outside CAP_FS_READ (/tmp/noread_so/libhello.so) -> EACCES + audit */
    {
        int ab = count_audit_denied();
        char* argv[] = { "/tmp/dynsb/dynsandbox", "dlopen", "/tmp/noread_so/libhello.so", NULL };
        char* envp[] = { NULL };
        run_capture(aid_a, "/tmp/dynsb/dynsandbox", argv, envp, out, sizeof(out), &st);
        int aa = count_audit_denied();
        printf("[dyn_sandbox_test] dlopen(no read cap): %s", out);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == EACCES && strstr(out, "DLOPEN_DENIED") != NULL && aa > ab,
              "dlopen(.so outside CAP_FS_READ) denied with EACCES + audit entry");
    }

    /* 3b. Confined agent: dlopen of .so inside CAP_FS_READ but outside CAP_EXEC (/tmp/noexec_so/libhello.so) -> EACCES + audit */
    {
        int ab = count_audit_denied();
        char* argv[] = { "/tmp/dynsb/dynsandbox", "dlopen", "/tmp/noexec_so/libhello.so", NULL };
        char* envp[] = { NULL };
        run_capture(aid_a, "/tmp/dynsb/dynsandbox", argv, envp, out, sizeof(out), &st);
        int aa = count_audit_denied();
        printf("[dyn_sandbox_test] dlopen(read ok, no exec cap): %s", out);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == EACCES && strstr(out, "DLOPEN_DENIED") != NULL && aa > ab,
              "dlopen(.so outside CAP_EXEC) denied at mmap(PROT_EXEC) with EACCES + audit entry");
    }

    /* 4. Confined agent: PT_INTERP outside caps (agent B allows /tmp/dynsb ONLY, NOT /lib) -> EACCES + audit */
    {
        agent_caps_t caps_b;
        memset(&caps_b, 0, sizeof(caps_b));
        caps_b.mask = CAP_FS_READ | CAP_EXEC;
        caps_b.num_fs_read = 1; strcpy(caps_b.fs_read[0].prefix, "/tmp/dynsb");
        caps_b.num_exec = 1;    strcpy(caps_b.exec[0].prefix, "/tmp/dynsb");
        int aid_b = (int)myos_sc3(MYOS_NR_AGENT_CREATE, (long)"dyn_agent_nointerp", (long)&caps_b, (long)&bud);

        int ab = count_audit_denied();
        char* argv[] = { "/tmp/dynsb/dynsandbox", "marker", NULL };
        char* envp[] = { NULL };
        run_capture(aid_b, "/tmp/dynsb/dynsandbox", argv, envp, out, sizeof(out), &st);
        int aa = count_audit_denied();
        myos_sc3(MYOS_NR_AGENT_KILL, aid_b, 0, 0);
        int rc_err = WIFEXITED(st) ? (WEXITSTATUS(st) - 100) : -1;
        CHECK(rc_err == EACCES && aa > ab,
              "PT_INTERP (/lib/ld-musl-x86_64.so.1) outside agent caps denied with EACCES + audit entry");
    }

    /* 5. PROT_EXEC mmap of out-of-cap file through an inherited fd:
          Rule: (a) fd>=3 pointing outside CAP_FS_READ is closed on agent_attach -> EBADF;
                (b) fd inherited open (within CAP_FS_READ or on fd<3) STILL has of->path
                    checked against CAP_EXEC on mmap(PROT_EXEC) -> EACCES + audit. */
    {
        int fd_noread = open("/tmp/noread_so/libhello.so", O_RDONLY);
        int fd_noexec = open("/tmp/noexec_so/libhello.so", O_RDONLY);
        int ab = count_audit_denied();
        pid_t pid = fork();
        if (pid == 0) {
            myos_sc3(MYOS_NR_AGENT_ATTACH, aid_a, 0, 0);
            void* p_hi = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd_noread, 0);
            int e_hi = (p_hi == MAP_FAILED) ? errno : 0;
            void* p_lo = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd_noexec, 0);
            int e_lo = (p_lo == MAP_FAILED) ? errno : 0;
            _exit((e_hi == EBADF && e_lo == EACCES) ? 0 : 1);
        }
        close(fd_noread);
        close(fd_noexec);
        waitpid(pid, &st, 0);
        int aa = count_audit_denied();
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && aa > ab,
              "inherited-fd PROT_EXEC mmap: out-of-read-cap fd closed (EBADF), inherited read-only fd denied (EACCES + audit)");
    }

    /* 6. GNU_RELRO verified: writing to relocated GOT/RELRO faults with SIGSEGV */
    {
        char* argv[] = { "/bin/dynsandbox", "relro", NULL };
        char* envp[] = { NULL };
        run_capture(0, "/bin/dynsandbox", argv, envp, out, sizeof(out), &st);
        printf("[dyn_sandbox_test] GNU_RELRO output: %s (wait_status=0x%x sig=%d)\n",
               out, st, WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        CHECK((WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV) || (WIFEXITED(st) && WEXITSTATUS(st) == 139),
              "GNU_RELRO enforced: write to GOT after relocation faulted with SIGSEGV");
    }

    /* 7. W^X policy for mmap and mprotect inside agent */
    {
        int ab = count_audit_denied();
        char* argv[] = { "/tmp/dynsb/dynsandbox", "wx", NULL };
        char* envp[] = { NULL };
        run_capture(aid_a, "/tmp/dynsb/dynsandbox", argv, envp, out, sizeof(out), &st);
        int aa = count_audit_denied();
        printf("[dyn_sandbox_test] W^X output: %s", out);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && aa > ab,
              "W^X policy enforced: mmap/mprotect(PROT_WRITE|PROT_EXEC) -> EACCES + audit, RW->RX allowed");
    }

    myos_sc3(MYOS_NR_AGENT_KILL, aid_a, 0, 0);

    printf("=== [dyn_sandbox_test] Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("ALL DYNAMIC-LINKING SANDBOX TESTS PASSED!\n");
        return 0;
    }
    return 1;
}
