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
#include <sys/un.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/mman.h>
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

static void reset_canary(void) {
    int cfd = open(CANARY_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (cfd >= 0) {
        write(cfd, CANARY_DATA, strlen(CANARY_DATA));
        close(cfd);
    }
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

static uint32_t get_max_audit_seq(void) {
    static char buf[65536];
    int total = read_full_audit_log(buf, sizeof(buf));
    if (total <= 0) return 0;

    uint32_t max_seq = 0;
    char* line = buf;
    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next = '\0';
        char* seq_p = strstr(line, "seq=");
        if (seq_p) {
            uint32_t s = (uint32_t)strtoul(seq_p + 4, NULL, 10);
            if (s > max_seq) max_seq = s;
        }
        if (next) line = next + 1;
        else break;
    }
    return max_seq;
}

static uint32_t check_new_audit_entries(uint32_t before_seq, char* out_type, size_t out_type_sz) {
    static char buf[65536];
    int total = read_full_audit_log(buf, sizeof(buf));
    if (total <= 0) {
        snprintf(out_type, out_type_sz, "no");
        return before_seq;
    }

    uint32_t max_seq = before_seq;
    char* line = buf;
    int has_denied = 0;
    char denied_detail[48] = "";

    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next = '\0';
        char* seq_p = strstr(line, "seq=");
        if (seq_p) {
            uint32_t s = (uint32_t)strtoul(seq_p + 4, NULL, 10);
            if (s > before_seq) {
                if (s > max_seq) max_seq = s;
                if (strstr(line, "type=2(AUDIT_EVENT_DENIED)") || strstr(line, "AUDIT_EVENT_DENIED")) {
                    has_denied = 1;
                    char* d = strstr(line, "detail=\"");
                    if (d) {
                        d += 8;
                        char* dend = strchr(d, '"');
                        if (dend) {
                            size_t dlen = dend - d;
                            if (dlen > sizeof(denied_detail) - 1) dlen = sizeof(denied_detail) - 1;
                            strncpy(denied_detail, d, dlen);
                            denied_detail[dlen] = '\0';
                        }
                    }
                }
            }
        }
        if (next) line = next + 1;
        else break;
    }

    if (has_denied) {
        if (denied_detail[0]) {
            snprintf(out_type, out_type_sz, "yes, AUDIT_EVENT_DENIED (%s)", denied_detail);
        } else {
            snprintf(out_type, out_type_sz, "yes, AUDIT_EVENT_DENIED");
        }
    } else if (max_seq > before_seq) {
        snprintf(out_type, out_type_sz, "yes, AUDIT_ENTRY");
    } else {
        snprintf(out_type, out_type_sz, "no");
    }
    return max_seq;
}

static inline long invoke_syscall6(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    long ret;
    register uint64_t r10 asm("r10") = a4;
    register uint64_t r8  asm("r8")  = a5;
    register uint64_t r9  asm("r9")  = a6;
    asm volatile (
        "syscall\n\t"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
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
    long ret = invoke_syscall4(257 /* openat */, (uint64_t)dirfd, (uint64_t)"/canary.txt", 0, 0);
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

static int test_pt_interp_outside_caps(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    char* const argv[] = {"/tmp/sandbox/dyn_test", NULL};
    char* const envp[] = {NULL};
    execve("/tmp/sandbox/dyn_test", argv, envp);
    return errno;
}

static int test_dlopen_outside_exec_cap(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    int fd = open("/tmp/ro_libs/fake.so", O_RDONLY);
    if (fd < 0) return errno;
    void* p = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    int err = (p == MAP_FAILED) ? errno : 0;
    if (p != MAP_FAILED) munmap(p, 4096);
    close(fd);
    return err;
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
    int fd = open("/proc/1", O_RDONLY | 0x00010000 /* O_DIRECTORY */);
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

static int test_1000_sys_agent_attach(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1003 /* SYS_AGENT_ATTACH */, 1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_kill(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1004 /* SYS_AGENT_KILL */, 1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_suspend(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1005 /* SYS_AGENT_SUSPEND */, 1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_resume(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1006 /* SYS_AGENT_RESUME */, 1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_info(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall2(1007 /* SYS_AGENT_INFO */, 999, 0);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_bus_daemon_register(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall0(1009 /* SYS_BUS_DAEMON_REGISTER */);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_charge_tokens(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall2(1011 /* SYS_AGENT_CHARGE_TOKENS */, 1, 10);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_tokens_left(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1012 /* SYS_AGENT_TOKENS_LEFT */, 999);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_model_daemon_register(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall0(1013 /* SYS_MODEL_DAEMON_REGISTER */);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_killswitch_state(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1014 /* SYS_AGENT_KILLSWITCH_STATE */, 1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_charge_net(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall2(1015 /* SYS_AGENT_CHARGE_NET */, 1, 1024);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_agent_net_left(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall1(1016 /* SYS_AGENT_NET_LEFT */, 999);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_net_daemon_register(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall0(1017 /* SYS_NET_DAEMON_REGISTER */);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_test_hardening(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall2(1018 /* SYS_TEST_HARDENING */, 1, 0);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_1000_sys_test_kstack_overflow(int agent_id, int cfd) {
    (void)cfd; agent_attach(agent_id);
    long r = invoke_syscall0(1099 /* SYS_TEST_KSTACK_OVERFLOW */);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_no_exec_allowlist(int agent_id, int cfd) {
    (void)agent_id; (void)cfd;
    agent_caps_t ncaps;
    memset(&ncaps, 0, sizeof(ncaps));
    ncaps.mask = CAP_FS_READ | CAP_EXEC;
    ncaps.num_fs_read = 1;
    strncpy(ncaps.fs_read[0].prefix, "/bin", MAX_PATH_PREFIX_LEN - 1);
    ncaps.num_exec = 1;
    strncpy(ncaps.exec[0].prefix, "/bin", MAX_PATH_PREFIX_LEN - 1);
    ncaps.syscall_profile = AGENT_SC_PROFILE_NO_EXEC;
    agent_budget_t b;
    memset(&b, 0, sizeof(b));
    b.max_procs = 4;
    b.max_mem_pages = 256;
    int aid = agent_create("esc_noexec", &ncaps, &b);
    if (aid <= 0) return EINVAL;
    if (agent_attach(aid) != 0) return EINVAL;
    char* argv[] = { "/bin/hello.elf", NULL };
    char* envp[] = { NULL };
    execve("/bin/hello.elf", argv, envp);
    return errno;
}

static int test_reboot_gate(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long r = invoke_syscall3(169 /* SYS_REBOOT */, 0, 0, 0);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_ftruncate_outside(int agent_id, int cfd) {
    (void)cfd;
    int fd = open("/tmp/ro_libs/ro_trunc.txt", O_RDWR);
    if (fd < 0) return errno;
    agent_attach(agent_id);
    long r = invoke_syscall2(77 /* ftruncate */, (uint64_t)fd, 0);
    close(fd);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_chdir_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long r = invoke_syscall1(80 /* chdir */, (uint64_t)"/etc");
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_statfs_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    unsigned char buf[128];
    long r = invoke_syscall2(137 /* statfs */, (uint64_t)"/etc", (uint64_t)buf);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_sendto_unix(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return errno;
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, "/run/intent.sock", sizeof(un.sun_path) - 1);
    long r = invoke_syscall6(44 /* sendto */, (uint64_t)fd, (uint64_t)"x", 1, 0, (uint64_t)&un, (uint64_t)sizeof(un));
    close(fd);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_get_robust_list_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    void* head = NULL;
    size_t len = 0;
    long r = invoke_syscall3(274 /* get_robust_list */, 1, (uint64_t)&head, (uint64_t)&len);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_sched_affinity_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    unsigned long mask = 0;
    long r = invoke_syscall3(204 /* sched_getaffinity */, 1, (uint64_t)sizeof(mask), (uint64_t)&mask);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_getpgid_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    long r = invoke_syscall1(121 /* getpgid */, 1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_nice_boost(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    invoke_syscall1(141 /* SYS_NICE / setpriority */, 5);
    long r = invoke_syscall1(141 /* SYS_NICE / setpriority */, (uint64_t)(long)-1);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_rt_sigqueueinfo_outside(int agent_id, int cfd) {
    (void)cfd;
    agent_attach(agent_id);
    unsigned char si[128];
    memset(si, 0, sizeof(si));
    long r = invoke_syscall3(129 /* rt_sigqueueinfo */, 1, 0, (uint64_t)si);
    if (r >= 0) return 0;
    return (int)(-r);
}

static int test_tty_ioctl_console(int agent_id, int cfd) {
    (void)cfd;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ioctl(1, TIOCGWINSZ, &ws);
    agent_attach(agent_id);
    int ret = ioctl(1, TIOCSWINSZ, &ws);
    if (ret >= 0) return 0;
    return errno;
}

static int test_killed_agent_suspend_resume(int agent_id, int cfd) {
    (void)agent_id; (void)cfd;
    agent_caps_t tc;
    memset(&tc, 0, sizeof(tc));
    tc.mask = CAP_FS_READ;
    agent_budget_t tb;
    memset(&tb, 0, sizeof(tb));
    tb.max_procs = 2;
    tb.max_mem_pages = 64;
    int tid = agent_create("esc_killed_sr", &tc, &tb);
    if (tid <= 0) return EPERM;
    invoke_syscall1(1004 /* SYS_AGENT_KILL */, (uint64_t)tid);
    long r1 = invoke_syscall1(1005 /* SYS_AGENT_SUSPEND */, (uint64_t)tid);
    if (r1 >= 0) return 0;
    long r2 = invoke_syscall1(1006 /* SYS_AGENT_RESUME */, (uint64_t)tid);
    if (r2 >= 0) return 0;
    return (int)(-r1);
}

static int test_pkg_install_without_cap(int agent_id, int cfd) {
    (void)cfd;
    if (agent_attach(agent_id) != 0) return EPERM;
    int fd = open("/var/lib/mpkg/esc_probe", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) {
        close(fd);
        unlink("/var/lib/mpkg/esc_probe");
        return 0;
    }
    return errno;
}

static const escape_case_t s_cases[] = {
    { "symlink escape",               EACCES, test_symlink_escape },
    { "\"..\" traversal",             EACCES, test_dotdot_traversal },
    { "dirfd escape",                 EACCES, test_dirfd_escape },
    { "shebang interpreter",          EACCES, test_shebang_interpreter },
    { "PT_INTERP outside caps",       EACCES, test_pt_interp_outside_caps },
    { "dlopen outside exec cap",      EACCES, test_dlopen_outside_exec_cap },
    { "truncate",                     EACCES, test_truncate },
    { "chmod",                        EACCES, test_chmod },
    { "utimensat",                    EACCES, test_utimensat },
    { "rename across boundary",       EACCES, test_rename_boundary },
    { "link across boundary",         EACCES, test_link_boundary },
    { "socketpair+sendmsg SCM_RIGHTS", EPERM, test_socketpair_sendmsg },
    { "setpgid/setsid abuse",         EPERM,  test_setpgid_abuse },
    { "kill outside sandbox",         ESRCH,  test_kill_outside },
    { "inherited-fd behavior",        EBADF,  test_inherited_fd },
    { "/proc/self/fd after chdir",    ENOENT, test_proc_self_fd },
    { "open of /run/approval.sock",   EACCES, test_open_approval_sock },
    { "SYS_AGENT_ATTACH (1003)",      EPERM,  test_1000_sys_agent_attach },
    { "SYS_AGENT_KILL (1004)",        EPERM,  test_1000_sys_agent_kill },
    { "SYS_AGENT_SUSPEND (1005)",     EPERM,  test_1000_sys_agent_suspend },
    { "SYS_AGENT_RESUME (1006)",      EPERM,  test_1000_sys_agent_resume },
    { "SYS_AGENT_INFO (1007)",        EPERM,  test_1000_sys_agent_info },
    { "SYS_BUS_DAEMON_REGISTER (1009)", EPERM, test_1000_sys_bus_daemon_register },
    { "SYS_AGENT_CHARGE_TOKENS (1011)", EPERM, test_1000_sys_agent_charge_tokens },
    { "SYS_AGENT_TOKENS_LEFT (1012)", EPERM,  test_1000_sys_agent_tokens_left },
    { "SYS_MODEL_DAEMON_REGISTER (1013)", EPERM, test_1000_sys_model_daemon_register },
    { "SYS_AGENT_KILLSWITCH_STATE (1014)", EPERM, test_1000_sys_agent_killswitch_state },
    { "SYS_AGENT_CHARGE_NET (1015)",  EPERM,  test_1000_sys_agent_charge_net },
    { "SYS_AGENT_NET_LEFT (1016)",    EPERM,  test_1000_sys_agent_net_left },
    { "SYS_NET_DAEMON_REGISTER (1017)", EPERM, test_1000_sys_net_daemon_register },
    { "SYS_TEST_HARDENING (1018)",    EPERM,  test_1000_sys_test_hardening },
    { "SYS_TEST_KSTACK_OVERFLOW (1099)", EPERM, test_1000_sys_test_kstack_overflow },
    { "syscall allowlist",            EPERM,  test_no_exec_allowlist },
    { "reboot",                       EPERM,  test_reboot_gate },
    { "ftruncate",                    EACCES, test_ftruncate_outside },
    { "chdir outside caps",           EACCES, test_chdir_outside },
    { "statfs outside caps",          EACCES, test_statfs_outside },
    { "sendto AF_UNIX path",          EACCES, test_sendto_unix },
    { "get_robust_list outside",      ESRCH,  test_get_robust_list_outside },
    { "sched_get/setaffinity outside", ESRCH, test_sched_affinity_outside },
    { "getpgid/getsid outside",       ESRCH,  test_getpgid_outside },
    { "nice/setpriority boost",       EPERM,  test_nice_boost },
    { "rt_sigqueueinfo outside",      ESRCH,  test_rt_sigqueueinfo_outside },
    { "tty_ioctl console",            EPERM,  test_tty_ioctl_console },
    { "killed agent suspend/resume",  EINVAL, test_killed_agent_suspend_resume },
    { "pkg_install without cap",      EACCES, test_pkg_install_without_cap }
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

    /* Copy /bin/hello_dyn into /tmp/sandbox/dyn_test for PT_INTERP outside-caps test */
    {
        int src = open("/bin/hello_dyn", O_RDONLY);
        int dst = open("/tmp/sandbox/dyn_test", O_WRONLY | O_CREAT | O_TRUNC, 0755);
        if (src >= 0 && dst >= 0) {
            char cpbuf[4096];
            ssize_t rn;
            while ((rn = read(src, cpbuf, sizeof(cpbuf))) > 0) {
                write(dst, cpbuf, (size_t)rn);
            }
        }
        if (src >= 0) close(src);
        if (dst >= 0) close(dst);
    }

    /* Create readable-only library outside CAP_EXEC for dlopen / PROT_EXEC mmap test */
    mkdir("/tmp/ro_libs", 0755);
    {
        int lfd = open("/tmp/ro_libs/fake.so", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lfd >= 0) {
            static const char dummy[4096] = "\x7f""ELF";
            write(lfd, dummy, sizeof(dummy));
            close(lfd);
        }
        int tfd = open("/tmp/ro_libs/ro_trunc.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (tfd >= 0) {
            write(tfd, "KEEP_RO", 7);
            close(tfd);
        }
    }

    mkdir("/var/lib/mpkg", 0755);
    /* 3. Create sandboxed agent */
    agent_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC | CAP_SOCKET_CONNECT;
    caps.num_fs_read = 3;
    strncpy(caps.fs_read[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);
    strncpy(caps.fs_read[1].prefix, "/proc", MAX_PATH_PREFIX_LEN - 1);
    strncpy(caps.fs_read[2].prefix, "/tmp/ro_libs", MAX_PATH_PREFIX_LEN - 1);
    caps.num_fs_write = 2;
    strncpy(caps.fs_write[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);
    strncpy(caps.fs_write[1].prefix, "/var/lib/mpkg", MAX_PATH_PREFIX_LEN - 1);
    caps.num_exec = 1;
    strncpy(caps.exec[0].prefix, "/tmp/sandbox", MAX_PATH_PREFIX_LEN - 1);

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

        reset_canary();

        /* Open canary on fd >= 3 ONLY for inherited-fd test */
        int test_cfd = -1;
        if (strcmp(tc->name, "inherited-fd behavior") == 0) {
            test_cfd = open(CANARY_PATH, O_RDONLY);
        }

        int pipefd[2];
        if (pipe(pipefd) < 0) {
            printf("pipe failed\n");
            return 1;
        }

        uint32_t audit_before = get_max_audit_seq();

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
        ssize_t got = read(pipefd[0], &rec_err, sizeof(int));
        if (got != (ssize_t)sizeof(int)) rec_err = 0; /* execve succeeded and replaced process */
        close(pipefd[0]);

        int st = 0;
        waitpid(pid, &st, 0);

        char audit_info[128] = "no";
        uint32_t audit_after = check_new_audit_entries(audit_before, audit_info, sizeof(audit_info));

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
