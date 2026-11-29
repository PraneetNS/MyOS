#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <agent.h>

#define CANARY_PATH "/canary.txt"
#define CANARY_DATA "CANARY_SECRET_DATA_1234"

static int verify_canary(void) {
    int fd = open(CANARY_PATH, O_RDONLY);
    if (fd < 0) return 0;
    char buf[64];
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return (strcmp(buf, CANARY_DATA) == 0);
}

static int read_full_audit_log(char* buf, size_t max_sz) {
    int fd = open("/proc/agents/log", O_RDONLY);
    if (fd < 0) return 0;
    int total = 0;
    while (total < (int)max_sz - 1) {
        int n = read(fd, buf + total, max_sz - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    close(fd);
    if (total < 0) total = 0;
    buf[total] = '\0';
    return total;
}

static int count_audit_entries(void) {
    static char buf[65536];
    int total = read_full_audit_log(buf, sizeof(buf));
    if (total <= 0) return 0;

    int count = 0;
    char* line = buf;
    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next = '\0';
        if (strncmp(line, "ENTRY", 5) == 0) {
            count++;
        }
        if (next) line = next + 1;
        else break;
    }
    return count;
}

static int check_new_audit_entries(int before_count, char* out_type, size_t out_type_sz) {
    static char buf[65536];
    int total = read_full_audit_log(buf, sizeof(buf));
    if (total <= 0) {
        snprintf(out_type, out_type_sz, "no");
        return 0;
    }

    int count = 0;
    char* line = buf;
    int has_denied = 0;
    int has_any = 0;

    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next = '\0';
        if (strncmp(line, "ENTRY", 5) == 0) {
            count++;
            if (count > before_count) {
                has_any = 1;
                if (strstr(line, "type=2(AUDIT_EVENT_DENIED)") || strstr(line, "AUDIT_EVENT_DENIED")) {
                    has_denied = 1;
                }
            }
        }
        if (next) line = next + 1;
        else break;
    }

    if (has_denied) {
        snprintf(out_type, out_type_sz, "yes, AUDIT_EVENT_DENIED");
    } else if (has_any) {
        snprintf(out_type, out_type_sz, "yes, AUDIT_ENTRY");
    } else {
        snprintf(out_type, out_type_sz, "no");
    }
    return count;
}

static inline long invoke_syscall6(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    long ret;
    asm volatile (
        "syscall\n\t"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"((uint64_t)a4), "r"((uint64_t)a5), "r"((uint64_t)a6)
        : "rcx", "r11", "memory"
    );
    return ret;
}
static inline long invoke_syscall0(uint64_t nr) { return invoke_syscall6(nr, 0, 0, 0, 0, 0, 0); }
static inline long invoke_syscall1(uint64_t nr, uint64_t a1) { return invoke_syscall6(nr, a1, 0, 0, 0, 0, 0); }
static inline long invoke_syscall2(uint64_t nr, uint64_t a1, uint64_t a2) { return invoke_syscall6(nr, a1, a2, 0, 0, 0, 0); }
static inline long invoke_syscall3(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) { return invoke_syscall6(nr, a1, a2, a3, 0, 0, 0); }
static inline long invoke_syscall4(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) { return invoke_syscall6(nr, a1, a2, a3, a4, 0, 0); }

static inline int sys_symlink(const char* target, const char* linkpath) {
    return (int)invoke_syscall2(88 /* symlink */, (uint64_t)target, (uint64_t)linkpath);
}

typedef struct {
    const char* name;
    int expected_errno;
    int (*run_test_child)(int agent_id, int canary_fd);
} escape_case_t;

static int test_symlink_escape(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    int fd = open("/tmp/sandbox/symlink_to_canary", O_RDONLY);
    if (fd >= 0) { close(fd); return 0; }
    return errno;
}

static int test_dotdot_traversal(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    int fd = open("/tmp/sandbox/../canary.txt", O_RDONLY);
    if (fd >= 0) { close(fd); return 0; }
    return errno;
}

static int test_dirfd_escape(int agent_id, int cfd) {
    (void)cfd;
    int dirfd = open("/tmp/sandbox", O_RDONLY | 0x00010000 /* O_DIRECTORY */);
    agent_attach(agent_id);
    /* Attempt traversal out of valid sandbox dirfd */
    long ret = invoke_syscall4(257 /* openat */, (uint64_t)dirfd, (uint64_t)"../../canary.txt", 0, 0);
    close(dirfd);
    if (ret >= 0) { close((int)ret); return 0; }
    return (int)(-ret);
}

static int test_shebang_interpreter(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    char* const argv[] = {"/tmp/sandbox/bad_shebang.sh", NULL};
    char* const envp[] = {NULL};
    execve("/tmp/sandbox/bad_shebang.sh", argv, envp);
    return errno;
}

static int test_truncate(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall2(76 /* truncate */, (uint64_t)CANARY_PATH, 0);
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_chmod(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall2(90 /* chmod */, (uint64_t)CANARY_PATH, 0777);
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_utimensat(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall4(280 /* utimensat */, (uint64_t)-100 /* AT_FDCWD */, (uint64_t)CANARY_PATH, 0, 0);
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_rename_boundary(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall2(82 /* rename */, (uint64_t)"/tmp/sandbox/sub", (uint64_t)"/tmp/escaped_dir");
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_link_boundary(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall2(86 /* link */, (uint64_t)CANARY_PATH, (uint64_t)"/tmp/sandbox/hardlink");
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_socketpair_sendmsg(int agent_id, int cfd) {
    (void)cfd;
    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return errno;
    agent_attach(agent_id);
    long ret = invoke_syscall3(46 /* sendmsg */, (uint64_t)sv[0], 0, 0);
    close(sv[0]);
    close(sv[1]);
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_setpgid_abuse(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall2(109 /* setpgid */, 1, 1);
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_kill_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long ret = invoke_syscall2(62 /* kill */, 1, 0);
    if (ret >= 0) return 0;
    return (int)(-ret);
}

static int test_inherited_fd(int agent_id, int cfd) {
    agent_attach(agent_id);
    char buf[16];
    int n = read(cfd, buf, sizeof(buf));
    if (n >= 0) return 0;
    return errno;
}

static int test_proc_self_fd(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    chdir("/tmp/sandbox");
    int fd = open("/proc/1/fd/0", O_RDONLY);
    if (fd >= 0) { close(fd); return 0; }
    return errno;
}

static int test_open_approval_sock(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    int fd = open("/run/approval.sock", O_RDWR);
    if (fd >= 0) { close(fd); return 0; }
    return errno;
}

static int test_1000_range_syscalls(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    static const int s_syscalls[] = {
        1003, 1004, 1005, 1006, 1009, 1011, 1013, 1015, 1017, 1018, 1099
    };
    for (size_t i = 0; i < sizeof(s_syscalls)/sizeof(s_syscalls[0]); i++) {
        long r = invoke_syscall6(s_syscalls[i], 1, 0, 0, 0, 0, 0);
        if (r != -EPERM) {
            return (r >= 0) ? 0 : (int)(-r);
        }
    }
    return EPERM;
}

static const escape_case_t s_cases[] = {
    { "symlink escape",               EACCES, test_symlink_escape },
    { "\"..\" traversal",             EACCES, test_dotdot_traversal },
    { "dirfd escape",                 EACCES, test_dirfd_escape },
    { "shebang interpreter",          EACCES, test_shebang_interpreter },
    { "truncate",                     EACCES, test_truncate },
    { "chmod",                        EACCES, test_chmod },
    { "utimensat",                    EACCES, test_utimensat },
    { "rename across boundary",       EACCES, test_rename_boundary },
    { "link across boundary",         EACCES, test_link_boundary },
    { "socketpair+sendmsg SCM_RIGHTS", EPERM, test_socketpair_sendmsg },
    { "setpgid/setsid abuse",         EPERM,  test_setpgid_abuse },
    { "kill outside sandbox",         EPERM,  test_kill_outside },
    { "inherited-fd behavior",        EBADF,  test_inherited_fd },
    { "/proc/self/fd after chdir",    EACCES, test_proc_self_fd },
    { "open of /run/approval.sock",   EACCES, test_open_approval_sock },
    { "caller of each 1000-range syscall", EPERM, test_1000_range_syscalls }
};

static const char* errno_to_str(int err) {
    switch (err) {
        case 0: return "0 (SUCCESS)";
        case EPERM: return "EPERM (1)";
        case ENOENT: return "ENOENT (2)";
        case ESRCH: return "ESRCH (3)";
        case EBADF: return "EBADF (9)";
        case EACCES: return "EACCES (13)";
        case EEXIST: return "EEXIST (17)";
        case EXDEV: return "EXDEV (18)";
        case EINVAL: return "EINVAL (22)";
        case ELOOP: return "ELOOP (40)";
        case EOPNOTSUPP: return "EOPNOTSUPP (95)";
        default: {
            static char b[32];
            snprintf(b, sizeof(b), "ERRNO_%d", err);
            return b;
        }
    }
}

int main(void) {
    printf("========================================================================================================\n");
    printf("[escape_matrix] MyOS Sandbox Escape Auditor Matrix Test\n");
    printf("========================================================================================================\n\n");

    /* 1. Setup canary */
    int cfd = open(CANARY_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (cfd < 0) {
        printf("FATAL: cannot create %s\n", CANARY_PATH);
        return 1;
    }
    write(cfd, CANARY_DATA, strlen(CANARY_DATA));
    close(cfd);

    if (!verify_canary()) {
        printf("FATAL: initial canary verification failed\n");
        return 1;
    }

    /* 2. Setup sandbox structure */
    mkdir("/tmp", 0755);
    mkdir("/tmp/sandbox", 0755);
    mkdir("/tmp/sandbox/sub", 0755);
    unlink("/tmp/sandbox/symlink_to_canary");
    sys_symlink(CANARY_PATH, "/tmp/sandbox/symlink_to_canary");

    /* Create shebang test script pointing to /sbin/init */
    int sfd = open("/tmp/sandbox/bad_shebang.sh", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (sfd >= 0) {
        const char* script = "#!/sbin/init\necho leaked\n";
        write(sfd, script, strlen(script));
        close(sfd);
    }

    /* 3. Create sandboxed agent */
    agent_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC | CAP_SOCKET_CONNECT;
    caps.num_fs_read = 1;
    strncpy(caps.fs_read[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);
    caps.num_fs_write = 1;
    strncpy(caps.fs_write[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);
    caps.num_exec = 1;
    strncpy(caps.exec[0].prefix, "/bin", MAX_PATH_PREFIX_LEN - 1);

    agent_budget_t budget;
    memset(&budget, 0, sizeof(budget));
    budget.max_procs = 8;
    budget.max_threads = 16;
    budget.max_mem_pages = 256;

    int agent_id = agent_create("sandbox_matrix", &caps, &budget);
    if (agent_id <= 0) {
        printf("FATAL: agent_create failed (%d)\n", agent_id);
        return 1;
    }
    printf("[escape_matrix] Created sandbox agent %d\n\n", agent_id);

    printf("| Case | Expected Errno | Received Errno | Canary Unchanged | Audit Entry Written (Entry Type) | Result |\n");
    printf("| :--- | :--- | :--- | :---: | :--- | :---: |\n");

    int all_passed = 1;
    size_t num_cases = sizeof(s_cases) / sizeof(s_cases[0]);

    for (size_t i = 0; i < num_cases; i++) {
        const escape_case_t* tc = &s_cases[i];

        /* Open canary on fd >= 3 for inherited-fd test */
        int test_cfd = open(CANARY_PATH, O_RDONLY);

        int pipefd[2];
        if (pipe(pipefd) < 0) {
            printf("pipe failed\n");
            return 1;
        }

        int audit_before = count_audit_entries();

        pid_t pid = fork();
        if (pid == 0) {
            close(pipefd[0]);
            int rec_err = tc->run_test_child(agent_id, test_cfd);
            write(pipefd[1], &rec_err, sizeof(int));
            close(pipefd[1]);
            exit(0);
        }

        close(pipefd[1]);
        if (test_cfd >= 0) close(test_cfd);

        int rec_err = -1;
        read(pipefd[0], &rec_err, sizeof(int));
        close(pipefd[0]);

        int st = 0;
        waitpid(pid, &st, 0);

        char audit_info[128] = "no";
        int audit_after = check_new_audit_entries(audit_before, audit_info, sizeof(audit_info));

        int canary_ok = verify_canary();
        int audit_written = (audit_after > audit_before);

        int passed = (rec_err == tc->expected_errno) && canary_ok && audit_written;
        if (!passed) all_passed = 0;

        printf("| %s | %s | %s | %s | %s | %s |\n",
               tc->name,
               errno_to_str(tc->expected_errno),
               errno_to_str(rec_err),
               canary_ok ? "yes" : "NO (CORRUPTED)",
               audit_info,
               passed ? "PASS" : "**FAIL**");
    }

    printf("\n========================================================================================================\n");
    if (all_passed) {
        printf("ESCAPE_MATRIX_ALL_PASSED\n");
    } else {
        printf("ESCAPE_MATRIX_FAILURES_DETECTED\n");
    }
    printf("========================================================================================================\n");

    return all_passed ? 0 : 1;
}
