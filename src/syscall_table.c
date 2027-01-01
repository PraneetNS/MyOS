#include "syscall_table.h"
#include "serial.h"
#include "vga.h"

/* Class dispatch handlers (distinct function pointers per policy class) */
#define DEFINE_CLASS_HANDLER(cname) \
    static void cname(struct syscall_args* regs) { syscall_handler_internal(regs); }

DEFINE_CLASS_HANDLER(sc_handle_fs_path)
DEFINE_CLASS_HANDLER(sc_handle_fs_fd)
DEFINE_CLASS_HANDLER(sc_handle_proc)
DEFINE_CLASS_HANDLER(sc_handle_signal)
DEFINE_CLASS_HANDLER(sc_handle_mem)
DEFINE_CLASS_HANDLER(sc_handle_net)
DEFINE_CLASS_HANDLER(sc_handle_time)
DEFINE_CLASS_HANDLER(sc_handle_info)
DEFINE_CLASS_HANDLER(sc_handle_sched)
DEFINE_CLASS_HANDLER(sc_handle_event)
DEFINE_CLASS_HANDLER(sc_handle_myos_priv)

/* Profile helper sets */
#define P_STD   SC_PROF_STANDARD
#define P_RO    SC_PROF_RO_RESEARCH
#define P_NONET SC_PROF_NO_NETWORK
#define P_NOEX  SC_PROF_NO_EXEC
#define P_STR   SC_PROF_STRICT

#define PROF_RUNTIME   (P_STD | P_RO | P_NONET | P_NOEX | P_STR)
#define PROF_FS_RO     (P_STD | P_RO | P_NONET | P_NOEX | P_STR)
#define PROF_FS_RW     (P_STD | P_NONET | P_NOEX)
#define PROF_EVENT_IO  (P_STD | P_RO | P_NONET | P_NOEX)
#define PROF_PROC_OPS  (P_STD | P_RO | P_NONET | P_NOEX)
#define PROF_PROC_EXEC (P_STD | P_RO | P_NONET)
#define PROF_NET_INET  (P_STD | P_RO | P_NONET | P_NOEX) /* AF_INET gated per-family in syscall_dispatch for P_RO/P_NONET; P_STR denies all */
#define PROF_HOST_ONLY SC_PROF_DENIED_ALL

static const syscall_policy_entry_t s_syscall_table[] = {
    /* === FS_FD: File-descriptor I/O & descriptor control === */
    { SYS_READ,        "read",        sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { SYS_WRITE,       "write",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FLOW_NET,                          PROF_RUNTIME },
    { SYS_CLOSE,       "close",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { SYS_LSEEK,       "lseek",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { SYS_FSTAT,       "fstat",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { __NR_pread64,    "pread64",     sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { __NR_readv,      "readv",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { __NR_writev,     "writev",      sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FLOW_NET,                          PROF_RUNTIME },
    { __NR_fstatfs,    "fstatfs",     sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_FS_RO },
    { SYS_GETDENTS,    "getdents64",  sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FS_CAP,         PROF_FS_RO },
    { __NR_getdents,   "getdents",    sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FS_CAP,         PROF_FS_RO },
    { __NR_fchdir,     "fchdir",      sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_FS_RO },
    { SYS_DUP,         "dup",         sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { SYS_DUP2,        "dup2",        sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { SYS_DUP3,        "dup3",        sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { SYS_FCNTL,       "fcntl",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { SYS_IOCTL,       "ioctl",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { SYS_TCGETATTR,   "tcgetattr",   sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_RUNTIME },
    { SYS_TCSETATTR,   "tcsetattr",   sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { SYS_PIPE,        "pipe",        sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { SYS_PIPE2,       "pipe2",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { __NR_flock,      "flock",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK,                          PROF_EVENT_IO },
    { __NR_pwrite64,   "pwrite64",    sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FLOW_NET,                          PROF_FS_RW },
    { __NR_sendfile,   "sendfile",    sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FLOW_NET,                          PROF_FS_RW },
    { SYS_FTRUNCATE,   "ftruncate",   sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FS_CAP,         PROF_FS_RW },
    { SYS_FCHMOD,      "fchmod",      sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FS_CAP,         PROF_FS_RW },
    { __NR_fchown,     "fchown",      sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK | SC_HOOK_FS_CAP,         PROF_FS_RW },
    { SYS_SYNC,        "fsync",       sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_SELF_ONLY,                         PROF_FS_RW },
    { __NR_fadvise64,  "fadvise64",   sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_fdatasync,  "fdatasync",   sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_SELF_ONLY,                         PROF_FS_RW },
    { 162,             "sync",        sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_SELF_ONLY,                         PROF_FS_RW },

    /* === FS_PATH: Path-taking filesystem operations === */
    { SYS_OPEN,        "open",        sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { SYS_OPENAT,      "openat",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { __NR_creat,      "creat",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_STAT,        "stat",        sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { __NR_lstat,      "lstat",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { SYS_NEWFSTATAT,  "newfstatat",  sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { __NR_statx,      "statx",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_SELF_ONLY,                     PROF_FS_RO },
    { SYS_READLINK,    "readlink",    sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { SYS_READLINKAT,  "readlinkat",  sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { __NR_access,     "access",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { SYS_FACCESSAT,   "faccessat",   sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { __NR_faccessat2, "faccessat2",  sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { SYS_CHDIR,       "chdir",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { __NR_statfs,     "statfs",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RO },
    { SYS_TRUNCATE,    "truncate",    sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_MKDIR,       "mkdir",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { __NR_mkdirat,    "mkdirat",     sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_RMDIR,       "rmdir",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_UNLINK,      "unlink",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_UNLINKAT,    "unlinkat",    sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_RENAME,      "rename",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_RENAMEAT,    "renameat",    sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_RENAMEAT2,   "renameat2",   sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_SYMLINK,     "symlink",     sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_SYMLINKAT,   "symlinkat",   sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { 86,              "link",        sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { 265,             "linkat",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_CHMOD,       "chmod",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_FCHMODAT,    "fchmodat",    sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { SYS_CHOWN,       "chown",       sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { __NR_lchown,     "lchown",      sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { __NR_fchownat,   "fchownat",    sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },
    { __NR_setxattr, "setxattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RW },
    { __NR_lsetxattr, "lsetxattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RW },
    { __NR_fsetxattr, "fsetxattr", sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK, PROF_FS_RW },
    { __NR_getxattr, "getxattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RO },
    { __NR_lgetxattr, "lgetxattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RO },
    { __NR_fgetxattr, "fgetxattr", sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK, PROF_FS_RO },
    { __NR_listxattr, "listxattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RO },
    { __NR_llistxattr, "llistxattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RO },
    { __NR_flistxattr, "flistxattr", sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK, PROF_FS_RO },
    { __NR_removexattr, "removexattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RW },
    { __NR_lremovexattr, "lremovexattr", sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP, PROF_FS_RW },
    { __NR_fremovexattr, "fremovexattr", sc_handle_fs_fd, SC_CLASS_FS_FD, SC_HOOK_FD_CHECK, PROF_FS_RW },
    { SYS_UTIMENSAT,   "utimensat",   sc_handle_fs_path, SC_CLASS_FS_PATH, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,     PROF_FS_RW },

    /* === PROC: Process lifecycle, exec, credentials, isolation === */
    { SYS_EXIT,           "exit",           sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_EXIT_GROUP,     "exit_group",     sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_GETPID,         "getpid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_gettid,        "gettid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_GETPPID,        "getppid",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_FORK,           "fork",           sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_PROC_OPS },
    { __NR_vfork,         "vfork",          sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_PROC_OPS },
    { SYS_CLONE,          "clone",          sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_PROC_OPS },
    { SYS_EXEC,           "execve",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_FS_CANON | SC_HOOK_FS_CAP,         PROF_PROC_EXEC },
    { SYS_WAITPID,        "wait4",          sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_PROC_OPS },
    { SYS_SETPGID,        "setpgid",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SANDBOX_VIS,                       PROF_PROC_OPS },
    { SYS_GETPGID,        "getpgid",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SANDBOX_VIS,                       PROF_PROC_OPS },
    { SYS_GETSID,         "getsid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SANDBOX_VIS,                       PROF_PROC_OPS },
    { SYS_SETSID,         "setsid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_PROC_OPS },
    { __NR_getpgrp,       "getpgrp",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_UMASK,          "umask",          sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_GETUID,         "getuid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_GETGID,         "getgid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_GETEUID,        "geteuid",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_GETEGID,        "getegid",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_getresuid,     "getresuid",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_getresgid,     "getresgid",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_getgroups,     "getgroups",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { SYS_SETUID,         "setuid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { SYS_SETGID,         "setgid",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { __NR_setreuid,      "setreuid",       sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { __NR_setregid,      "setregid",       sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { __NR_setresuid,     "setresuid",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { __NR_setresgid,     "setresgid",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { __NR_setgroups,     "setgroups",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { __NR_arch_prctl,    "arch_prctl",     sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_prctl,         "prctl",          sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_EVENT_IO },
    { __NR_set_tid_address, "set_tid_address", sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                      PROF_RUNTIME },
    { __NR_set_robust_list, "set_robust_list", sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                      PROF_RUNTIME },
    { __NR_get_robust_list, "get_robust_list", sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SANDBOX_VIS,                    PROF_PROC_OPS },
    { SYS_GETRLIMIT,      "getrlimit",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_SELF_ONLY,                         PROF_RUNTIME },
    { __NR_setrlimit,     "setrlimit",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_PROC_OPS },
    { SYS_PRLIMIT64,      "prlimit64",      sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_RUNTIME },
    { __NR_mount,         "mount",          sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_HOST_ONLY },
    { __NR_umount2,       "umount2",        sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_HOST_ONLY },
    { SYS_REBOOT,         "reboot",         sc_handle_proc, SC_CLASS_PROC, SC_HOOK_AGENT_GATE,                        PROF_HOST_ONLY },

    /* === SIGNAL: Signal delivery & handlers === */
    { SYS_KILL,             "kill",             sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SANDBOX_VIS,               PROF_PROC_OPS },
    { __NR_tkill,           "tkill",            sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SANDBOX_VIS,               PROF_PROC_OPS },
    { __NR_tgkill,          "tgkill",           sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SANDBOX_VIS,               PROF_PROC_OPS },
    { __NR_rt_sigqueueinfo, "rt_sigqueueinfo",  sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SANDBOX_VIS,               PROF_PROC_OPS },
    { SYS_SIGACTION,        "rt_sigaction",     sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_RUNTIME },
    { SYS_SIGPROCMASK,      "rt_sigprocmask",   sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_RUNTIME },
    { SYS_SIGRETURN,        "rt_sigreturn",     sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_RUNTIME },
    { SYS_PAUSE,            "pause",            sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_EVENT_IO },
    { SYS_ALARM,            "alarm",            sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_EVENT_IO },
    { __NR_rt_sigpending,   "rt_sigpending",    sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_RUNTIME },
    { __NR_rt_sigtimedwait, "rt_sigtimedwait",  sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_EVENT_IO },
    { __NR_rt_sigsuspend,   "rt_sigsuspend",    sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_EVENT_IO },
    { __NR_sigaltstack,     "sigaltstack",      sc_handle_signal, SC_CLASS_SIGNAL, SC_HOOK_SELF_ONLY,                 PROF_RUNTIME },

    /* === MEM: Virtual memory, futex, W^X === */
    { SYS_BRK,          "brk",        sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { SYS_MMAP,         "mmap",       sc_handle_mem, SC_CLASS_MEM, SC_HOOK_FS_CAP | SC_HOOK_WX_CHECK,               PROF_RUNTIME },
    { SYS_MUNMAP,       "munmap",     sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { SYS_MPROTECT,     "mprotect",   sc_handle_mem, SC_CLASS_MEM, SC_HOOK_WX_CHECK,                                PROF_RUNTIME },
    { SYS_MSYNC,        "msync",      sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_madvise,     "madvise",    sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_mlock,       "mlock",      sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_munlock,     "munlock",    sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_mlockall,    "mlockall",   sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_munlockall,  "munlockall", sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_membarrier,  "membarrier", sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },
    { __NR_futex,       "futex",      sc_handle_mem, SC_CLASS_MEM, SC_HOOK_SELF_ONLY,                               PROF_RUNTIME },

    /* === NET: Sockets & networking === */
    { SYS_SOCKET,       "socket",      sc_handle_net, SC_CLASS_NET, SC_HOOK_NET_CAP,                                PROF_NET_INET },
    { SYS_BIND,         "bind",        sc_handle_net, SC_CLASS_NET, SC_HOOK_NET_CAP,                                PROF_NET_INET },
    { SYS_LISTEN,       "listen",      sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_ACCEPT,       "accept",      sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { __NR_accept4,     "accept4",     sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_CONNECT,      "connect",     sc_handle_net, SC_CLASS_NET, SC_HOOK_NET_CAP | SC_HOOK_FLOW_NET,                                PROF_NET_INET },
    { SYS_SHUTDOWN,     "shutdown",    sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_GETSOCKNAME,  "getsockname", sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_GETPEERNAME,  "getpeername", sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_SOCKETPAIR,   "socketpair",  sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_EVENT_IO },
    { SYS_SENDTO,       "sendto",      sc_handle_net, SC_CLASS_NET, SC_HOOK_NET_CAP | SC_HOOK_FLOW_NET,                                PROF_NET_INET },
    { SYS_RECVFROM,     "recvfrom",    sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_SETSOCKOPT,   "setsockopt",  sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { SYS_GETSOCKOPT,   "getsockopt",  sc_handle_net, SC_CLASS_NET, SC_HOOK_FD_CHECK,                               PROF_NET_INET },
    { 46,               "sendmsg",     sc_handle_net, SC_CLASS_NET, SC_HOOK_AGENT_GATE,                             PROF_NET_INET },
    { 47,               "recvmsg",     sc_handle_net, SC_CLASS_NET, SC_HOOK_AGENT_GATE,                             PROF_NET_INET },

    /* === TIME: Clocks & sleeps === */
    { SYS_TIME,             "time",            sc_handle_time, SC_CLASS_TIME, SC_HOOK_SELF_ONLY,                    PROF_RUNTIME },
    { SYS_GETTIMEOFDAY,     "gettimeofday",    sc_handle_time, SC_CLASS_TIME, SC_HOOK_SELF_ONLY,                    PROF_RUNTIME },
    { SYS_CLOCK_GETTIME,    "clock_gettime",   sc_handle_time, SC_CLASS_TIME, SC_HOOK_SELF_ONLY,                    PROF_RUNTIME },
    { __NR_clock_getres,    "clock_getres",    sc_handle_time, SC_CLASS_TIME, SC_HOOK_SELF_ONLY,                    PROF_RUNTIME },
    { SYS_NANOSLEEP,        "nanosleep",       sc_handle_time, SC_CLASS_TIME, SC_HOOK_SELF_ONLY,                    PROF_RUNTIME },
    { __NR_clock_nanosleep, "clock_nanosleep", sc_handle_time, SC_CLASS_TIME, SC_HOOK_SELF_ONLY,                    PROF_RUNTIME },

    /* === INFO: Read-only system/process metadata === */
    { SYS_UNAME,        "uname",     sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },
    { SYS_SYSINFO,      "sysinfo",   sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },
    { __NR_getrusage,   "getrusage", sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },
    { SYS_GETRANDOM,    "getrandom", sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },
    { SYS_GETCWD,       "getcwd",    sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },
    { __NR_getcpu,      "getcpu",    sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },
    { __NR_rseq,        "rseq",      sc_handle_info, SC_CLASS_INFO, SC_HOOK_SELF_ONLY,                              PROF_RUNTIME },

    /* === SCHED: CPU scheduling & priority === */
    { __NR_sched_yield,       "sched_yield",       sc_handle_sched, SC_CLASS_SCHED, SC_HOOK_SELF_ONLY,              PROF_RUNTIME },
    { __NR_sched_getaffinity, "sched_getaffinity", sc_handle_sched, SC_CLASS_SCHED, SC_HOOK_SANDBOX_VIS,            PROF_RUNTIME },
    { __NR_sched_setaffinity, "sched_setaffinity", sc_handle_sched, SC_CLASS_SCHED, SC_HOOK_SANDBOX_VIS,            PROF_PROC_OPS },
    { SYS_NICE,               "setpriority",       sc_handle_sched, SC_CLASS_SCHED, SC_HOOK_AGENT_GATE,             PROF_PROC_OPS },

    /* === EVENT: Multiplexing & event/timer/signal fds === */
    { SYS_POLL,             "poll",             sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_ppoll,           "ppoll",            sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_select,          "select",           sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_pselect6,        "pselect6",         sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_epoll_create,    "epoll_create",     sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_epoll_create1,   "epoll_create1",    sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_epoll_ctl,       "epoll_ctl",        sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_epoll_wait,      "epoll_wait",       sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_epoll_pwait,     "epoll_pwait",      sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_eventfd,         "eventfd",          sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_eventfd2,        "eventfd2",         sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_timerfd_create,  "timerfd_create",   sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_timerfd_settime, "timerfd_settime",  sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_timerfd_gettime, "timerfd_gettime",  sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_signalfd,        "signalfd",         sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },
    { __NR_signalfd4,       "signalfd4",        sc_handle_event, SC_CLASS_EVENT, SC_HOOK_FD_CHECK,                  PROF_EVENT_IO },

    /* === MYOS_PRIV: MyOS agent/daemon/testing custom range (1000..1099) === */
    { SYS_TICKS,                  "myos_ticks",             sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_SELF_ONLY,  PROF_PROC_OPS },
    { SYS_FREE_FRAMES,            "myos_free_frames",       sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_SELF_ONLY,  PROF_PROC_OPS },
    { SYS_AGENT_CREATE,           "agent_create",           sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_PROC_OPS },
    { SYS_AGENT_ATTACH,           "agent_attach",           sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_KILL,             "agent_kill",             sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_SUSPEND,          "agent_suspend",          sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_RESUME,           "agent_resume",           sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_INFO,             "agent_info",             sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_SANDBOX_VIS, PROF_PROC_OPS },
    { SYS_SOCK_PEERINFO,          "sock_peerinfo",          sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_FD_CHECK,   PROF_PROC_OPS },
    { SYS_BUS_DAEMON_REGISTER,    "bus_daemon_register",    sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AUDIT_APPEND,           "audit_append",           sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_PROC_OPS },
    { SYS_AGENT_CHARGE_TOKENS,    "agent_charge_tokens",    sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_TOKENS_LEFT,      "agent_tokens_left",      sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_PROC_OPS },
    { SYS_MODEL_DAEMON_REGISTER,  "model_daemon_register",  sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_KILLSWITCH_STATE, "agent_killswitch_state", sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_PROC_OPS },
    { SYS_AGENT_CHARGE_NET,       "agent_charge_net",       sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { SYS_AGENT_NET_LEFT,         "agent_net_left",         sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_PROC_OPS },
    { SYS_FLOW_QUERY,             "flow_query",             sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_FD_CHECK | SC_HOOK_FLOW_QUERY, PROF_RUNTIME },
    { SYS_FLOW_ADD,               "flow_add",               sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_FLOW_ADD, PROF_RUNTIME },
    { SYS_NET_DAEMON_REGISTER,    "net_daemon_register",    sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
#if defined(MYOS_TESTING) && MYOS_TESTING
    { SYS_TEST_HARDENING,         "test_hardening",         sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
    { 1099,                       "test_kstack_overflow",   sc_handle_myos_priv, SC_CLASS_MYOS_PRIV, SC_HOOK_AGENT_GATE, PROF_HOST_ONLY },
#endif
};

static const size_t s_syscall_table_count = sizeof(s_syscall_table) / sizeof(s_syscall_table[0]);

/* Position in the table + 1 for each number that is not too large, filled in by the first call */
#define INDEXED_SYSCALLS 1024
static uint8_t s_index[INDEXED_SYSCALLS];
static int s_index_ready;
_Static_assert(sizeof(s_syscall_table) / sizeof(s_syscall_table[0]) < 255, "the index needs a larger type");

const syscall_policy_entry_t* syscall_policy_lookup(uint32_t nr) {
    if (nr < INDEXED_SYSCALLS && s_index_ready) return s_index[nr] ? &s_syscall_table[s_index[nr] - 1] : NULL;
    if (!s_index_ready) {
        for (size_t i = s_syscall_table_count; i-- > 0;) /* backwards: the first of two entries counts, as below */
            if (s_syscall_table[i].nr < INDEXED_SYSCALLS) s_index[s_syscall_table[i].nr] = (uint8_t)(i + 1);
        s_index_ready = 1;
    }
    for (size_t i = 0; i < s_syscall_table_count; i++) {
        if (s_syscall_table[i].nr == nr) {
            return &s_syscall_table[i];
        }
    }
    return NULL;
}

const char* syscall_policy_class_name(syscall_policy_class_t cls) {
    switch (cls) {
        case SC_CLASS_FS_PATH:   return "FS_PATH";
        case SC_CLASS_FS_FD:     return "FS_FD";
        case SC_CLASS_PROC:      return "PROC";
        case SC_CLASS_SIGNAL:    return "SIGNAL";
        case SC_CLASS_MEM:       return "MEM";
        case SC_CLASS_NET:       return "NET";
        case SC_CLASS_TIME:      return "TIME";
        case SC_CLASS_INFO:      return "INFO";
        case SC_CLASS_SCHED:     return "SCHED";
        case SC_CLASS_EVENT:     return "EVENT";
        case SC_CLASS_MYOS_PRIV: return "MYOS_PRIV";
        default:                 return "NONE";
    }
}

const syscall_policy_entry_t* syscall_policy_table_entries(size_t* count_out) {
    if (count_out) *count_out = s_syscall_table_count;
    return s_syscall_table;
}

void syscall_table_validate_or_panic(void) {
    for (size_t i = 0; i < s_syscall_table_count; i++) {
        const syscall_policy_entry_t* e = &s_syscall_table[i];
        if (e->policy_class == SC_POLICY_NONE ||
            e->policy_class > SC_CLASS_MYOS_PRIV ||
            !e->name || !e->name[0] || !e->handler || e->required_hooks == 0) {
            serial_printf("\n*** KERNEL PANIC [syscall_table]: invalid entry idx=%lu nr=%u name=%s class=%d hooks=0x%x ***\n",
                          (unsigned long)i, e->nr, e->name ? e->name : "NULL",
                          (int)e->policy_class, e->required_hooks);
            terminal_writestring("\n*** KERNEL PANIC [syscall_table]: unclassed syscall entry! ***\n");
            asm volatile ("cli");
            for (;;) asm volatile ("hlt");
        }
        for (size_t j = i + 1; j < s_syscall_table_count; j++) {
            if (s_syscall_table[j].nr == e->nr) {
                serial_printf("\n*** KERNEL PANIC [syscall_table]: duplicate syscall nr=%u (%s vs %s) ***\n",
                              e->nr, e->name, s_syscall_table[j].name);
                asm volatile ("cli");
                for (;;) asm volatile ("hlt");
            }
        }
    }
    serial_printf("[syscall_table] Verified %lu classified syscall policy entries across 11 classes (fail-closed)\n",
                  (unsigned long)s_syscall_table_count);
}
