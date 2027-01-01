#include "filesystem.h"
#include "uaccess.h"
#include "syscall.h"
#include "trace.h"
#include "syscall_table.h"
#include "idt.h"
#include "vga.h"
#include "scheduler.h"
#include "process.h"
#include "fs.h"
#include "kheap.h"
#include "pipe.h"
#include "elf.h"
#include "usermode.h"
#include "vmm.h"
#include "serial.h"
#include "keyboard.h"
#include "bcache.h"
#include "blkdev.h"
#include "io.h"
#include "vfs.h"
#include "errno.h"
#include "timer.h"
#include "clock.h"
#include "pmm.h"
#include "paging.h"
#include "vma.h"
#include "uaccess.h"
#include "tty.h"
#include "devfs.h"
#include "signal.h"
#include "rtc.h"
#include "kstack.h"
#include "fpu.h"
#include "kmutex.h"
#include "tmpfs.h"
#include "socket.h"
#include "pty.h"
#include "random.h"
#include "agent.h"
#include "flow.h"
#include "futex.h"
#include "epoll.h"
#include "stress.h"
#include <string.h>

#include "../libmyos/include/myos_syscalls.h"

#define PROT_NONE       0x0
#define PROT_READ       0x1
#define PROT_WRITE      0x2
#define PROT_EXEC       0x4

#define MAP_SHARED      0x01
#define MAP_PRIVATE     0x02
#define MAP_FIXED       0x10
#define MAP_ANON        0x20
#define MAP_ANONYMOUS   0x20
#define MAP_FAILED      ((void*)-1)

#define WNOHANG        1

extern void isr128(void); /* defined in isr.s */

int validate_user_buffer(const void* ptr, uint64_t len, int write) {
    if (len == 0) return 0;
    if (!ptr) return -EFAULT;

    process_t* me = scheduler_current();
    if (!me || me->is_kernel_task) return 0;

    uint64_t start = (uint64_t) ptr;
    uint64_t end = start + len;
    if (end < start) return -EFAULT;
    if (start < 0x1000 || end > 0x0000800000000000ULL) return -EFAULT;

    if (me->vma_list) {
        /* Auto-expand stack VMA downward if buffer is within valid user stack range */
        if (start >= USER_STACK_BOTTOM && end <= USER_STACK_TOP) {
            vma_grow_stack(me, start);
        }

        uint64_t cur = start;
        while (cur < end) {
            uint32_t prot;
            if (!vma_rights(me, cur, &prot, &cur)) return -EFAULT;
            if (!(prot & (write ? VMA_PROT_WRITE : VMA_PROT_READ))) return -EFAULT;
        }
        return 0;
    }

    if (!me->as.pml4) return 0;
    uint64_t* pml4 = me->as.pml4;
    uint64_t page_start = start & ~0xFFFULL;
    uint64_t page_end = (end - 1) & ~0xFFFULL;

    for (uint64_t va = page_start;; va += 4096) {
        uint64_t pml4_idx = (va >> 39) & 0x1FF;
        uint64_t pdpt_idx = (va >> 30) & 0x1FF;
        uint64_t pd_idx   = (va >> 21) & 0x1FF;
        uint64_t pt_idx   = (va >> 12) & 0x1FF;

        if (!(pml4[pml4_idx] & PAGE_PRESENT) || !(pml4[pml4_idx] & PAGE_USER)) return -EFAULT;
        uint64_t* pdpt = (uint64_t*) P2V(pml4[pml4_idx] & ~0xFFFULL);
        if (!(pdpt[pdpt_idx] & PAGE_PRESENT) || !(pdpt[pdpt_idx] & PAGE_USER)) return -EFAULT;
        uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);
        if (!(pd[pd_idx] & PAGE_PRESENT) || !(pd[pd_idx] & PAGE_USER)) return -EFAULT;
        uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);
        if (!(pt[pt_idx] & PAGE_PRESENT) || !(pt[pt_idx] & PAGE_USER)) return -EFAULT;
        if (write && !(pt[pt_idx] & PAGE_WRITE)) return -EFAULT;

        if (va >= page_end) break;
    }

    return 0;
}

int validate_user_string_max(const char* s, int max_len) {
    if (!s) return -EFAULT;

    process_t* me = scheduler_current();
    if (!me || me->is_kernel_task) return 0;

    uint64_t va = (uint64_t) s;
    if (va < 0x1000 || va >= 0x0000800000000000ULL) return -EFAULT;

    if (me->vma_list) {
        if (va >= USER_STACK_BOTTOM && va < USER_STACK_TOP) {
            vma_grow_stack(me, va);
        }
        uint32_t prot;
        uint64_t end;
        if (!vma_rights(me, va, &prot, &end) || !(prot & VMA_PROT_READ)) return -EFAULT;
        int len = 0;
        while (1) {
            if (va >= end && (!vma_rights(me, va, &prot, &end) || !(prot & VMA_PROT_READ))) return -EFAULT;
            char c = *(const char*) va;
            if (c == '\0') return 0;
            len++;
            if (len > max_len) return -ENAMETOOLONG;
            va++;
            if (va >= 0x0000800000000000ULL) return -EFAULT;
        }
    }

    if (!me->as.pml4) return 0;
    uint64_t* pml4 = me->as.pml4;
    int len = 0;

    while (1) {
        if (va < 0x1000 || va >= 0x0000800000000000ULL) return -EFAULT;
        uint64_t pml4_idx = (va >> 39) & 0x1FF;
        uint64_t pdpt_idx = (va >> 30) & 0x1FF;
        uint64_t pd_idx   = (va >> 21) & 0x1FF;
        uint64_t pt_idx   = (va >> 12) & 0x1FF;

        if (!(pml4[pml4_idx] & PAGE_PRESENT) || !(pml4[pml4_idx] & PAGE_USER)) return -EFAULT;
        uint64_t* pdpt = (uint64_t*) P2V(pml4[pml4_idx] & ~0xFFFULL);
        if (!(pdpt[pdpt_idx] & PAGE_PRESENT) || !(pdpt[pdpt_idx] & PAGE_USER)) return -EFAULT;
        uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);
        if (!(pd[pd_idx] & PAGE_PRESENT) || !(pd[pd_idx] & PAGE_USER)) return -EFAULT;
        uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);
        if (!(pt[pt_idx] & PAGE_PRESENT) || !(pt[pt_idx] & PAGE_USER)) return -EFAULT;

        uint64_t page_limit = (va & ~0xFFFULL) + 4096;
        while (va < page_limit) {
            char c = *(const char*) va;
            if (c == '\0') return 0;
            len++;
            if (len > max_len) return -ENAMETOOLONG;
            va++;
            if (va >= 0x0000800000000000ULL) return -EFAULT;
        }
    }
}

int validate_user_string(const char* s) {
    return validate_user_string_max(s, PATH_MAX);
}



typedef struct {
    uint32_t mask;
    uint32_t num_fs_read;
    agent_path_rule_t fs_read[MAX_PATH_RULES];
    uint32_t num_fs_write;
    agent_path_rule_t fs_write[MAX_PATH_RULES];
    uint32_t num_exec;
    agent_path_rule_t exec[MAX_PATH_RULES];
    uint32_t num_connect;
    agent_path_rule_t connect[MAX_PATH_RULES];
    uint32_t num_bus_call;
    agent_path_rule_t bus_call[MAX_PATH_RULES];
    uint32_t num_bus_provide;
    agent_path_rule_t bus_provide[MAX_PATH_RULES];
} agent_caps_v3_t;

typedef struct {
    uint32_t mask;
    uint32_t num_fs_read;
    agent_path_rule_t fs_read[MAX_PATH_RULES];
    uint32_t num_fs_write;
    agent_path_rule_t fs_write[MAX_PATH_RULES];
    uint32_t num_exec;
    agent_path_rule_t exec[MAX_PATH_RULES];
    uint32_t num_connect;
    agent_path_rule_t connect[MAX_PATH_RULES];
    uint32_t num_bus_call;
    agent_path_rule_t bus_call[MAX_PATH_RULES];
    uint32_t num_bus_provide;
    agent_path_rule_t bus_provide[MAX_PATH_RULES];
    uint32_t num_window_observe;
    agent_path_rule_t window_observe[MAX_PATH_RULES];
    uint32_t num_window_act;
    agent_path_rule_t window_act[MAX_PATH_RULES];
    uint32_t model_backends;
} agent_caps_v4_t;

typedef struct {
    int id;
    char name[AGENT_NAME_MAX];
    int owner_pid;
    int parent_agent_id;
    agent_state_t state;
    agent_caps_v3_t caps;
    agent_budget_t budget;
    agent_usage_t usage;
} agent_info_v3_t;

typedef struct {
    int id;
    char name[AGENT_NAME_MAX];
    int owner_pid;
    int parent_agent_id;
    agent_state_t state;
    agent_caps_v4_t caps;
    agent_budget_t budget;
    agent_usage_t usage;
} agent_info_v4_t;

static size_t kstrlen(const char* s) {
    size_t len = 0;
    while (s && s[len]) len++;
    return len;
}

static int kstrcmp(const char* s1, const char* s2) {
    if (!s1 && !s2) return 0;
    if (!s1) return -1;
    if (!s2) return 1;
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

static const char* kstrstr(const char* haystack, const char* needle) {
    if (!haystack || !needle) return 0;
    if (!*needle) return haystack;
    for (; *haystack; haystack++) {
        const char* h = haystack;
        const char* n = needle;
        while (*h && *n && (*h == *n)) {
            h++;
            n++;
        }
        if (!*n) return haystack;
    }
    return 0;
}

static void kernel_stat_to_linux_stat64(const struct stat* ks, struct linux_stat64* ls) {
    memset(ls, 0, sizeof(*ls));
    ls->st_dev = ks->st_dev;
    ls->st_ino = ks->st_ino;
    ls->st_mode = ks->st_mode;
    ls->st_nlink = ks->st_nlink;
    ls->st_uid = ks->st_uid;
    ls->st_gid = ks->st_gid;
    ls->st_rdev = 0;
    ls->st_size = ks->st_size;
    ls->st_blksize = ks->st_blksize ? ks->st_blksize : 512;
    ls->st_blocks = ks->st_blocks;
    ls->st_atim.tv_sec = ks->st_atime;
    ls->st_atim.tv_nsec = ks->st_atime_nsec;
    ls->st_mtim.tv_sec = ks->st_mtime;
    ls->st_mtim.tv_nsec = ks->st_mtime_nsec;
    ls->st_ctim.tv_sec = ks->st_ctime;
    ls->st_ctim.tv_nsec = ks->st_ctime_nsec;
}

static int resolve_dirfd_base(process_t* me, int dirfd, const char* path, const char** base_out) {
    if (path && path[0] == '/') {
        *base_out = "/";
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        *base_out = me->cwd;
        return 0;
    }
    if (dirfd < 0 || dirfd >= MAX_FDS || !me->fds[dirfd]) {
        return -EBADF;
    }
    open_file_t* dof = me->fds[dirfd];
    if (dof->type != OPEN_FILE_VNODE || !dof->vnode || dof->vnode->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    *base_out = dof->path[0] ? dof->path : me->cwd;
    return 0;
}

static uint32_t proc_rlim_nofile(process_t* p) {
    if (!p || !p->group || p->group->rlim_nofile_cur == 0) return MAX_FDS;
    uint32_t lim = p->group->rlim_nofile_cur;
    if (lim > MAX_FDS) lim = MAX_FDS;
    return lim;
}

static int alloc_fd_slot_from(process_t* p, int min_fd) {
    if (!p || min_fd < 0) return -EINVAL;
    uint32_t lim = proc_rlim_nofile(p);
    for (uint32_t i = (uint32_t)min_fd; i < lim; i++) {
        if (!p->fds[i]) return (int)i;
    }
    return -EMFILE;
}

static int fd_install_from(process_t* p, int min_fd, open_file_t* of, uint8_t fd_flags) {
    if (!p || !of || min_fd < 0) return -EINVAL;
    uint64_t f = irq_save();
    uint32_t lim = proc_rlim_nofile(p);
    for (uint32_t i = (uint32_t)min_fd; i < lim; i++) {
        if (!p->fds[i]) {
            p->fds[i] = of;
            p->fd_flags[i] = fd_flags;
            irq_restore(f);
            return (int)i;
        }
    }
    irq_restore(f);
    return -EMFILE;
}

static open_file_t* fd_get_ref(process_t* p, int fd) {
    if (!p || fd < 0 || fd >= MAX_FDS) return 0;
    uint64_t f = irq_save();
    open_file_t* of = p->fds[fd];
    if (of) open_file_ref(of);
    irq_restore(f);
    return of;
}

static int is_restricted_ld_env(const char* s) {
    if (!s) return 0;
    const char* p1 = "LD_PRELOAD=";
    const char* p2 = "LD_LIBRARY_PATH=";
    int m1 = 1;
    for (int i = 0; p1[i]; i++) { if (s[i] != p1[i]) { m1 = 0; break; } }
    if (m1) return 1;
    int m2 = 1;
    for (int i = 0; p2[i]; i++) { if (s[i] != p2[i]) { m2 = 0; break; } }
    return m2;
}

static int do_sys_openat(int dirfd, const char* path, int flags, int mode) {
    int err = validate_user_string(path);
    if (err != 0) return err;

    process_t* me = scheduler_current();
    const char* base_cwd = me->cwd;
    err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
    if (err != 0) return err;

    char full_path[PATH_MAX];
    vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));

    if (me->agent_id > 0) {
#ifdef MYOS_MUTATE_OPENAT_DIRFD
        if (dirfd == AT_FDCWD)
#endif
        {
            if (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, full_path, "open_write");
                if (aerr < 0) return aerr;
            }
            if (((flags & 3) == O_RDONLY) || (flags & O_RDWR)) {
                int aerr = agent_check_access(me, CAP_FS_READ, full_path, "open_read");
                if (aerr < 0) return aerr;
            }
        }
    }

    /* Quick pre-check for RLIMIT_NOFILE before resolving; real slot is claimed atomically below */
    if (alloc_fd_slot_from(me, 0) < 0) return -EMFILE;

    vnode_t* vn = 0;
    char resolved_canon[PATH_MAX];
    resolved_canon[0] = '\0';
    /* A file that must be new: a link with that name counts as "exists", wherever it points */
    int must_be_new = (flags & O_CREAT) && (flags & O_EXCL);
    int follow = (flags & O_NOFOLLOW) || must_be_new ? 0 : 1;
    int ret = vfs_resolve_path_ex(path, base_cwd, &vn, follow, resolved_canon, sizeof(resolved_canon));
    if (ret == 0 && vn) {
        if ((flags & O_NOFOLLOW) && !must_be_new && vfs_is_symlink(vn, 0, 0) > 0) {
            vnode_unref(vn);
            return -ELOOP;
        }
        if ((flags & O_DIRECTORY) && vn->type != VNODE_DIR) {
            vnode_unref(vn);
            return -ENOTDIR;
        }
#ifndef MYOS_MUTATE_SYMLINK
        if (me->agent_id > 0 && resolved_canon[0] && kstrcmp(resolved_canon, full_path) != 0) {
            if (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, resolved_canon, "open_write");
                if (aerr < 0) { vnode_unref(vn); return aerr; }
            }
            if (((flags & 3) == O_RDONLY) || (flags & O_RDWR)) {
                int aerr = agent_check_access(me, CAP_FS_READ, resolved_canon, "open_read");
                if (aerr < 0) { vnode_unref(vn); return aerr; }
            }
        }
#endif
        if ((flags & O_CREAT) && (flags & O_EXCL)) {
            vnode_unref(vn);
            return -EEXIST;
        }
        if (vn->type == VNODE_DIR && ((flags & (O_WRONLY | O_RDWR | O_TRUNC | O_CREAT)))) {
            vnode_unref(vn);
            return -EISDIR;
        }
        if (flags & O_TRUNC) {
            if (vn->ops && vn->ops->truncate) {
                int terr = vn->ops->truncate(vn, 0);
                if (terr < 0) { /* read-only or full: the file keeps its contents */
                    vnode_unref(vn);
                    return terr;
                }
                vn->size = 0;
            }
        }
    } else {
        if (ret == -ELOOP || ret == -ENOTDIR || ret == -ENAMETOOLONG || ret == -EIO) {
            return ret;
        }
        if (!(flags & O_CREAT)) {
            return -ENOENT;
        }
        /* Create file */
        vnode_t* parent = 0;
        char child_name[NAME_MAX + 1];
        char parent_canon[PATH_MAX];
        parent_canon[0] = '\0';
        ret = vfs_resolve_parent_ex(path, base_cwd, &parent, child_name, sizeof(child_name), parent_canon, sizeof(parent_canon));
        if (ret != 0 || !parent) {
            return (ret ? ret : -ENOENT);
        }
        if (me->agent_id > 0 && parent_canon[0]) {
            char target_canon[PATH_MAX];
            vfs_path_canonical(child_name, parent_canon, target_canon, sizeof(target_canon));
            int aerr = agent_check_access(me, CAP_FS_WRITE, target_canon, "open_create");
            if (aerr < 0) { vnode_unref(parent); return aerr; }
            int ci = 0;
            while (target_canon[ci] && ci < PATH_MAX - 1) { resolved_canon[ci] = target_canon[ci]; ci++; }
            resolved_canon[ci] = '\0';
        } else {
            vfs_path_canonical(child_name, parent_canon[0] ? parent_canon : base_cwd, resolved_canon, sizeof(resolved_canon));
        }
        if (!parent->ops || !parent->ops->create) {
            vnode_unref(parent);
            return -ENOSYS;
        }
        ret = parent->ops->create(parent, child_name, &vn);
        vnode_unref(parent);
        if (ret != 0 || !vn) {
            return ret;
        }
        /* open() of libmyos passes mode 0 whatever the program said, so 0 means the default */
        if ((mode & 07777) != 0 && vn->ops && vn->ops->chmod) vn->ops->chmod(vn, (uint32_t) mode & 07777U & ~me->umask_val);
    }

    if (devfs_is_ptmx_vnode(vn)) {
        vnode_t* master_vn = NULL;
        int pty_err = pty_create(&master_vn);
        vnode_unref(vn);
        if (pty_err != 0 || !master_vn) {
            return (pty_err ? pty_err : -ENOMEM);
        }
        vn = master_vn;
    }

    if (me->agent_id > 0) {
        int berr = agent_charge_open_fd(me->agent_id);
        if (berr < 0) { vnode_unref(vn); return berr; }
    }

    open_file_type_t of_type = (vn->type == VNODE_CONSOLE) ? OPEN_FILE_CONSOLE : OPEN_FILE_VNODE;
    open_file_t* of = open_file_alloc(of_type, vn, flags);
    vnode_unref(vn);
    if (!of) {
        if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
        return -ENFILE;
    }
    of->owner_agent_id = me->agent_id;
    if (flags & O_APPEND) {
        of->offset = vn->size;
    }
    const char* psrc = resolved_canon[0] ? resolved_canon : full_path;
    int pi = 0;
    while (psrc[pi] && pi < 255) { of->path[pi] = psrc[pi]; pi++; }
    of->path[pi] = '\0';

    int slot = fd_install_from(me, 0, of, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (slot < 0) {
        open_file_unref(of);
        return slot;
    }
    return slot;
}

static int do_sys_fstat(int fd, struct linux_stat64* u_ls) {
    int err = validate_user_buffer(u_ls, sizeof(struct linux_stat64), 1);
    if (err != 0) return err;

    process_t* me = scheduler_current();
    if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
        return -EBADF;
    }

    struct stat ks;
    memset(&ks, 0, sizeof(ks));
    int ret = -EBADF;

    open_file_t* of = me->fds[fd];
    if (of->type == OPEN_FILE_CONSOLE) {
        if (of->vnode) {
            ret = vfs_stat(of->vnode, &ks);
        } else {
            ks.st_dev = 0; ks.st_ino = 0; ks.st_mode = S_IFCHR | 0666;
            ks.st_nlink = 1; ks.st_size = 0; ks.st_blksize = 512; ks.st_blocks = 0;
            ret = 0;
        }
    } else if (of->type == OPEN_FILE_PIPE) {
        ks.st_mode = S_IFIFO | 0600;
        ks.st_nlink = 1;
        ks.st_blksize = 512;
        ret = 0;
    } else if (of->type == OPEN_FILE_VNODE && of->vnode) {
        ret = vfs_stat(of->vnode, &ks);
    } else if (of->type == OPEN_FILE_SOCKET && of->sock) {
        ret = socket_stat((socket_t*) of->sock, &ks);
    }

    if (ret == 0) {
        struct linux_stat64 ls;
        kernel_stat_to_linux_stat64(&ks, &ls);
        if (copy_to_user(u_ls, &ls, sizeof(ls)) != 0) {
            return -EFAULT;
        }
    }
    return ret;
}

/* The file of a path whose owner, times or attributes are wanted. The caller lets go of it. */
static int file_for_attributes(process_t* me, int dirfd, const char* path, int follow, uint32_t cap, const char* what, vnode_t** vn) {
    int err = validate_user_string(path);
    if (err != 0) return err;
    const char* base_cwd = me->cwd;
    err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
    if (err != 0) return err;
    char canon[PATH_MAX];
    vfs_path_canonical(path, base_cwd, canon, sizeof(canon));
    if (me->agent_id > 0) {
        err = agent_check_access(me, cap, canon, what);
        if (err < 0) return err;
    }
    canon[0] = '\0';
    *vn = 0;
    err = vfs_resolve_path_ex(path, base_cwd, vn, follow, canon, sizeof(canon));
    if (err != 0 || !*vn) return err ? err : -ENOENT;
    if (me->agent_id > 0 && canon[0]) {
        err = agent_check_access(me, cap, canon, what);
        if (err < 0) {
            vnode_unref(*vn);
            return err;
        }
    }
    return 0;
}

static int fd_for_attributes(process_t* me, int fd, uint32_t cap, const char* what, vnode_t** vn) {
    if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) return -EBADF;
    open_file_t* of = me->fds[fd];
    if (of->type != OPEN_FILE_VNODE || !of->vnode) return -EOPNOTSUPP;
    if (me->agent_id > 0) {
        if (!of->path[0]) return -EACCES;
        int err = agent_check_access(me, cap, of->path, what);
        if (err < 0) return err;
    }
    *vn = of->vnode;
    vnode_ref(*vn);
    return 0;
}

static int change_owner(process_t* me, vnode_t* vn, uint32_t uid, uint32_t gid) {
    if (!vn->ops || !vn->ops->chown || (uid == 0xFFFFFFFFU && gid == 0xFFFFFFFFU)) return 0; /* as before: no owners there */
    struct stat st;
    if (me->agent_id > 0) { /* only to what it is already */
        int rc = vfs_stat(vn, &st);
        if (rc != 0) return rc;
        return (uid == 0xFFFFFFFFU || uid == st.st_uid) && (gid == 0xFFFFFFFFU || gid == st.st_gid) ? 0 : -EPERM;
    }
    return vn->ops->chown(vn, uid, gid);
}

static int change_times(vnode_t* vn, const struct timespec* utimes) {
    struct timespec t[2] = { { 0, UTIME_NOW }, { 0, UTIME_NOW } };
    if (utimes && copy_from_user(t, utimes, sizeof(t)) != 0) return -EFAULT;
    for (int i = 0; i < 2; i++)
        if (t[i].tv_nsec != UTIME_NOW && t[i].tv_nsec != UTIME_OMIT && (t[i].tv_nsec < 0 || t[i].tv_nsec >= (int64_t)NS_PER_SEC)) return -EINVAL;
    return vn->ops && vn->ops->utimens ? vn->ops->utimens(vn, t) : 0;
}

/* getxattr and its relatives: an access to one file whose attributes are in `vn` */
static int64_t attributes(process_t* me, vnode_t* vn, int what, const char* uname, void* uvalue, uint64_t size, int flags) {
    enum { SET, GET, LIST, REMOVE };
    char name[XATTR_NAME_MAX + 1];
    if (what != LIST) {
        int err = validate_user_string(uname);
        if (err != 0) return err;
        size_t n = 0;
        do {
            if (n > XATTR_NAME_MAX) return -ERANGE;
            if (copy_from_user(&name[n], uname + n, 1) != 0) return -EFAULT;
        } while (name[n++]);
        if (n == 1) return -ERANGE;
        /* Other names will hold what the system says about a file */
        if (me->agent_id > 0 && (what == SET || what == REMOVE) && strncmp(name, "user.", 5) != 0) return -EPERM;
    }
    if (!vn->ops || !vn->ops->getxattr) return what == LIST ? 0 : -EOPNOTSUPP;
    if (what == SET && (flags & ~(XATTR_CREATE | XATTR_REPLACE))) return -EINVAL;
    if (what == SET && size > XATTR_SIZE_MAX) return -E2BIG;
    if (what == REMOVE) return vn->ops->setxattr(vn, name, NULL, 0, 0);
    if (size > XATTR_SIZE_MAX) size = XATTR_SIZE_MAX;
    uint8_t* value = kmalloc(size ? size : 1);
    if (!value) return -ENOMEM;
    int64_t rc;
    if (what == SET) {
        rc = size && copy_from_user(value, uvalue, size) != 0 ? -EFAULT : vn->ops->setxattr(vn, name, value, (uint32_t)size, flags);
    } else {
        rc = what == GET ? vn->ops->getxattr(vn, name, value, (uint32_t)size) : vn->ops->listxattr(vn, (char*)value, (uint32_t)size);
        if (rc > 0 && size && copy_to_user(uvalue, value, (uint64_t)rc) != 0) rc = -EFAULT;
    }
    kfree(value);
    return rc;
}

static int do_sys_statat(int dirfd, const char* path, struct linux_stat64* u_ls, int flags) {
    int err = validate_user_string(path);
    if (err != 0) return err;

    if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
        return do_sys_fstat(dirfd, u_ls);
    }

    err = validate_user_buffer(u_ls, sizeof(struct linux_stat64), 1);
    if (err != 0) return err;

    process_t* me = scheduler_current();
    const char* base_cwd = me->cwd;
    err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
    if (err != 0) return err;

    char full_path[PATH_MAX];
    vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));
    if (me->agent_id > 0) {
        int aerr = agent_check_access(me, CAP_FS_READ, full_path, "stat");
        if (aerr < 0) return aerr;
    }

    vnode_t* vn = 0;
    char resolved_canon[PATH_MAX];
    resolved_canon[0] = '\0';
    int follow = (flags & AT_SYMLINK_NOFOLLOW) ? 0 : 1;
    int ret = vfs_resolve_path_ex(path, base_cwd, &vn, follow, resolved_canon, sizeof(resolved_canon));
    if (ret != 0 || !vn) {
        return (ret ? ret : -ENOENT);
    }

    if (me->agent_id > 0 && resolved_canon[0]) {
        int aerr = agent_check_access(me, CAP_FS_READ, resolved_canon, "stat");
        if (aerr < 0) {
            vnode_unref(vn);
            return aerr;
        }
    }

    struct stat ks;
    memset(&ks, 0, sizeof(ks));
    ret = vfs_stat(vn, &ks);
    vnode_unref(vn);
    if (ret == 0) {
        struct linux_stat64 ls;
        kernel_stat_to_linux_stat64(&ks, &ls);
        if (copy_to_user(u_ls, &ls, sizeof(ls)) != 0) {
            return -EFAULT;
        }
    }
    return ret;
}

static int do_sys_symlinkat(const char* target, int newdirfd, const char* linkpath) {
    int err = validate_user_string(target);
    if (err != 0) return err;
    err = validate_user_string(linkpath);
    if (err != 0) return err;

    process_t* me = scheduler_current();
    const char* base_cwd = me->cwd;
    err = resolve_dirfd_base(me, newdirfd, linkpath, &base_cwd);
    if (err != 0) return err;

    char full_path[PATH_MAX];
    vfs_path_canonical(linkpath, base_cwd, full_path, sizeof(full_path));
    if (me->agent_id > 0) {
        int aerr = agent_check_access(me, CAP_FS_WRITE, full_path, "symlink");
        if (aerr < 0) return aerr;
    }

    vnode_t* existing = 0;
    if (vfs_resolve_path_ex(linkpath, base_cwd, &existing, 0, 0, 0) == 0 && existing) {
        vnode_unref(existing);
        return -EEXIST;
    }

    vnode_t* parent = 0;
    char child_name[NAME_MAX + 1];
    char parent_canon[PATH_MAX];
    parent_canon[0] = '\0';
    int ret = vfs_resolve_parent_ex(linkpath, base_cwd, &parent, child_name, sizeof(child_name), parent_canon, sizeof(parent_canon));
    if (ret != 0 || !parent) return (ret ? ret : -ENOENT);

    if (me->agent_id > 0 && parent_canon[0]) {
        char target_canon[PATH_MAX];
        vfs_path_canonical(child_name, parent_canon, target_canon, sizeof(target_canon));
        int aerr = agent_check_access(me, CAP_FS_WRITE, target_canon, "symlink");
        if (aerr < 0) { vnode_unref(parent); return aerr; }
    }

    if (parent->ops && parent->ops->symlink) {
        char* text = (char*) kmalloc(PATH_MAX);
        if (!text) {
            vnode_unref(parent);
            return -ENOMEM;
        }
        strncpy(text, target, PATH_MAX - 1);
        text[PATH_MAX - 1] = '\0';
        ret = parent->ops->symlink(parent, child_name, text);
        kfree(text);
        vnode_unref(parent);
        return ret;
    }

    if (!parent->ops || !parent->ops->create) {
        vnode_unref(parent);
        return -ENOSYS;
    }

    vnode_t* vn = 0;
    ret = parent->ops->create(parent, child_name, &vn);
    vnode_unref(parent);
    if (ret != 0 || !vn) return (ret ? ret : -EIO);

    char* sym_buf = (char*) kmalloc(520);
    if (!sym_buf) {
        vnode_unref(vn);
        return -ENOMEM;
    }
    const char* hdr = "MYOSLNK\n";
    int pos = 0;
    for (int i = 0; i < 8; i++) sym_buf[pos++] = hdr[i];
    for (int i = 0; target[i] && pos < 511; i++) sym_buf[pos++] = target[i];

    if (!vn->ops || !vn->ops->write) {
        kfree(sym_buf);
        vnode_unref(vn);
        return -EIO;
    }
    int wn = vn->ops->write(vn, 0, (const uint8_t*)sym_buf, (uint32_t)pos);
    kfree(sym_buf);
    vnode_unref(vn);
    return (wn == pos) ? 0 : -EIO;
}

static int do_sys_readlinkat(int dirfd, const char* path, char* buf, size_t bufsiz) {
    if (bufsiz == 0) return -EINVAL;
    int err = validate_user_string(path);
    if (err != 0) return err;
    err = validate_user_buffer(buf, bufsiz, 1);
    if (err != 0) return err;

    process_t* me = scheduler_current();
    const char* base_cwd = me->cwd;
    err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
    if (err != 0) return err;

    char full_path[PATH_MAX];
    vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));
    if (me->agent_id > 0) {
        int aerr = agent_check_access(me, CAP_FS_READ, full_path, "readlink");
        if (aerr < 0) return aerr;
    }

    vnode_t* vn = 0;
    char resolved_canon[PATH_MAX];
    resolved_canon[0] = '\0';
    int ret = vfs_resolve_path_ex(path, base_cwd, &vn, 0, resolved_canon, sizeof(resolved_canon));
    if (ret != 0 || !vn) return (ret ? ret : -ENOENT);

    if (me->agent_id > 0 && resolved_canon[0]) {
        int aerr = agent_check_access(me, CAP_FS_READ, resolved_canon, "readlink");
        if (aerr < 0) {
            vnode_unref(vn);
            return aerr;
        }
    }

    char target_buf[512];
    int len = vfs_is_symlink(vn, target_buf, sizeof(target_buf));
    vnode_unref(vn);
    if (len <= 0) return -EINVAL;

    size_t to_copy = ((size_t)len < bufsiz) ? (size_t)len : bufsiz;
    if (copy_to_user(buf, target_buf, (uint32_t)to_copy) != 0) return -EFAULT;
    return (int)to_copy;
}

/* For nanosleep: sleep, and say how much was left if a signal ended it */
static int finish_sleep(uint64_t until, struct timespec* rem) {
    const int err = timer_sleep(until);
    if (err == -EINTR && rem && validate_user_buffer(rem, sizeof(*rem), 1) == 0) {
        const uint64_t now = clock_ns(), left = until > now ? until - now : 0;
        struct timespec krem = { (int64_t)(left / NS_PER_SEC), (int64_t)(left % NS_PER_SEC) };
        copy_to_user(rem, &krem, sizeof(krem));
    }
    return err;
}

void syscall_handler_internal(struct syscall_args* regs) {
    agent_killswitch_check_deferred();
    STRESS_PREEMPT("syscall_entry", 16);
    process_t* me_syscall_proc = scheduler_current();
    if (me_syscall_proc) me_syscall_proc->current_syscall = regs->eax;
    switch (regs->eax) {
        case SYS_WRITE: {
            int fd = (int) regs->ebx;
            const void* buf = (const void*) regs->ecx;
            uint32_t len = regs->edx > 0x7FFFF000ULL ? 0x7FFFF000U : (uint32_t) regs->edx; /* as Linux */

            int err = validate_user_buffer(buf, len, 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            open_file_t* of = fd_get_ref(me, fd);
            if (!of) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }

            int n = vfs_write(of, buf, len);
            open_file_unref(of);
            regs->eax = (uint32_t) n;
            break;
        }

        case SYS_EXIT: {
            int status = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (!me->group || me->group->num_threads <= 1 || me->tid == me->pid) {
                serial_printf("[ok] process exited (pid %d, status %d)\n", me->pid, status);
            }
            scheduler_exit_current(status); /* never returns */
            break;
        }

        case SYS_EXIT_GROUP: {
            int status = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (me->group) {
                /* Wait for any sibling thread holding a kernel mutex or in an uninterruptible
                 * DMA/kmutex wait to complete its bounded critical section and unlock cleanly
                 * before zombifying the thread group (prevents permanent mutex deadlock). */
                uint32_t drain_deadline = timer_get_ticks() + 500; /* up to 5s safety bound */
                while ((int32_t)(drain_deadline - timer_get_ticks()) > 0) {
                    int busy = 0;
                    int any_ready = 0;
                    for (int i = 0; i < MAX_PROCESSES; i++) {
                        process_t* other = process_table_entry(i);
                        if (other && other != me && other->group == me->group &&
                            other->state != PROC_UNUSED && other->state != PROC_ZOMBIE) {
                            if (other->kmutex_held_count > 0 || other->uninterruptible_wait) {
                                other->sig_pending |= sigmask(SIGKILL);
                                busy = 1;
                                if (other->state == PROC_READY) any_ready = 1;
                            }
                        }
                    }
                    if (!busy) break;
                    if (any_ready) {
                        scheduler_yield();
                    } else {
                        /* Sibling is sleeping on a bounded hardware IRQ (e.g. virtio-blk); wait 1 tick */
                        timer_sleep_enqueue(me, timer_get_ticks() + 1);
                        me->state = PROC_WAITING;
                        scheduler_wait_or_idle(me);
                        timer_sleep_dequeue(me);
                    }
                }

                for (int i = 0; i < MAX_PROCESSES; i++) {
                    process_t* other = process_table_entry(i);
                    if (other && other != me && other->group == me->group && other->state != PROC_UNUSED && other->state != PROC_ZOMBIE) {
                        timer_sleep_dequeue(other);
                        futex_handle_thread_exit(other);
                        if (other->active_wait_of) {
                            open_file_t* wof = other->active_wait_of;
                            other->active_wait_of = NULL;
                            open_file_unref(wof);
                        }
                        other->num_poll_channels = 0;
                        other->wait_channel = 0;
                        if (other->clear_child_tid) {
                            int zero = 0;
                            if (copy_to_user(other->clear_child_tid, &zero, sizeof(int)) == 0) {
                                futex_wake((uint32_t*)other->clear_child_tid, 1, 0xFFFFFFFF);
                            }
                            other->clear_child_tid = 0;
                        }
                        if (other->agent_id > 0) {
                            agent_thread_exited(other->agent_id);
                            other->agent_id = 0;
                        }
                        other->exit_code = status;
                        other->state = PROC_ZOMBIE;
                        scheduler_zombie_thread();
                    }
                }
                me->group->num_threads = 1;
            }
            serial_printf("[ok] process exited (pid %d, status %d)\n", me->pid, status);
            scheduler_exit_current(status); /* never returns */
            break;
        }

        case SYS_GETPID:
            regs->eax = (uint32_t) scheduler_current()->pid;
            break;

        case __NR_gettid:
            regs->eax = (uint32_t) scheduler_current()->tid;
            break;

        case SYS_OPEN: {
            const char* path = (const char*) regs->ebx;
            int flags = (int) regs->ecx;
            int mode = (int) regs->edx;
            regs->eax = (uint32_t) do_sys_openat(AT_FDCWD, path, flags, mode);
            break;
        }

        case SYS_OPENAT: {
            int dirfd = (int) regs->ebx;
            const char* path = (const char*) regs->ecx;
            int flags = (int) regs->edx;
            int mode = (int) regs->esi;
            regs->eax = (uint32_t) do_sys_openat(dirfd, path, flags, mode);
            break;
        }

        case __NR_creat: {
            const char* path = (const char*) regs->ebx;
            int mode = (int) regs->ecx;
            regs->eax = (uint32_t) do_sys_openat(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode);
            break;
        }

        case SYS_READ: {
            int fd = (int) regs->ebx;
            void* buf = (void*) regs->ecx;
            uint32_t len = regs->edx > 0x7FFFF000ULL ? 0x7FFFF000U : (uint32_t) regs->edx; /* as Linux */

            int err = validate_user_buffer(buf, len, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            open_file_t* of = fd_get_ref(me, fd);
            if (!of) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }

            int n = vfs_read(of, buf, len);
            open_file_unref(of);
            regs->eax = (uint32_t) n;
            break;
        }

        case SYS_CLOSE: {
            int fd = (int) regs->ebx;
            process_t* me = scheduler_current();
            open_file_t* of = 0;
            if (fd >= 0 && fd < MAX_FDS) {
                uint64_t f = irq_save();
                of = me->fds[fd];
                me->fds[fd] = 0;
                me->fd_flags[fd] = 0;
                irq_restore(f);
            }
            if (of) {
                vfs_close(of);
                regs->eax = 0;
            } else {
                regs->eax = (uint32_t) -EBADF;
            }
            break;
        }



        case SYS_FORK:
        case __NR_vfork: {
            process_t* me = scheduler_current();
            int error;
            process_t* child = process_fork(me, regs->raw, &error);
            regs->eax = child ? (uint64_t) child->pid : (uint64_t) error;
            break;
        }

        case SYS_CLONE: {
            unsigned long clone_flags = (unsigned long) regs->ebx;
            void* child_stack = (void*) regs->ecx;
            int* ptid = (int*) regs->edx;
            int* ctid = (int*) regs->esi;
            unsigned long newtls = (unsigned long) regs->edi;

            process_t* me = scheduler_current();
            process_t* child = NULL;
            int err = process_clone(me, clone_flags, child_stack, ptid, ctid, newtls, regs->raw, &child);
            if (err != 0 || !child) {
                regs->eax = (uint64_t) (err != 0 ? err : -EINVAL);
                break;
            }
            regs->eax = (uint64_t) child->tid;
            break;
        }

        case SYS_PIPE:
        case SYS_PIPE2: {
            int* user_fds = (int*) regs->ebx;
            int pipe_flags = (regs->eax == SYS_PIPE2) ? (int) regs->ecx : 0;
            if (regs->eax == SYS_PIPE2 && (pipe_flags & ~(O_CLOEXEC | O_NONBLOCK | O_NONBLOCK_LINUX))) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            int err = validate_user_buffer(user_fds, sizeof(int) * 2, 1);
            if (err != 0) {
                regs->eax = (uint32_t) err;
                break;
            }

            process_t* me = scheduler_current();
            int fd0 = alloc_fd_slot_from(me, 0);
            int fd1 = (fd0 >= 0) ? alloc_fd_slot_from(me, fd0 + 1) : -1;
            if (fd0 < 0 || fd1 < 0) {
                regs->eax = (uint32_t) -EMFILE;
                break;
            }

            if (me->agent_id > 0) {
                int b0 = agent_charge_open_fd(me->agent_id);
                if (b0 < 0) { regs->eax = (uint32_t) b0; break; }
                int b1 = agent_charge_open_fd(me->agent_id);
                if (b1 < 0) { agent_uncharge_open_fd(me->agent_id); regs->eax = (uint32_t) b1; break; }
            }

            pipe_t* p = 0;
            err = pipe_create(me->agent_id, &p);
            if (err != 0) {
                if (me->agent_id > 0) { agent_uncharge_open_fd(me->agent_id); agent_uncharge_open_fd(me->agent_id); }
                regs->eax = (uint32_t) err;
                break;
            }

            int rflags = O_RDONLY | (pipe_flags & (O_NONBLOCK | O_NONBLOCK_LINUX));
            int wflags = O_WRONLY | (pipe_flags & (O_NONBLOCK | O_NONBLOCK_LINUX));
            open_file_t* of_read = open_file_alloc(OPEN_FILE_PIPE, 0, rflags);
            if (!of_read) {
                pipe_close_end(p, O_RDONLY);
                pipe_close_end(p, O_WRONLY);
                if (me->agent_id > 0) { agent_uncharge_open_fd(me->agent_id); agent_uncharge_open_fd(me->agent_id); }
                regs->eax = (uint32_t) -ENFILE;
                break;
            }

            open_file_t* of_write = open_file_alloc(OPEN_FILE_PIPE, 0, wflags);
            if (!of_write) {
                of_read->pipe = 0;
                open_file_unref(of_read);
                pipe_close_end(p, O_RDONLY);
                pipe_close_end(p, O_WRONLY);
                if (me->agent_id > 0) { agent_uncharge_open_fd(me->agent_id); agent_uncharge_open_fd(me->agent_id); }
                regs->eax = (uint32_t) -ENFILE;
                break;
            }

            of_read->pipe = p;
            of_write->pipe = p;
            of_read->owner_agent_id = me->agent_id;
            of_write->owner_agent_id = me->agent_id;

            uint8_t cloexec = (pipe_flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
            me->fds[fd0] = of_read;
            me->fd_flags[fd0] = cloexec;
            me->fds[fd1] = of_write;
            me->fd_flags[fd1] = cloexec;

            user_fds[0] = fd0;
            user_fds[1] = fd1;
            regs->eax = 0;
            break;
        }

        case SYS_EXEC: {
            const char* name = (const char*) regs->ebx;
            const char* const* uargv = (const char* const*) regs->ecx;
            const char* const* uenvp = (const char* const*) regs->edx;

            int err = validate_user_string(name);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_EXEC, name, "exec");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }

            #define EXEC_MAX_ARGS   CONFIG_EXEC_ARGS
            #define EXEC_MAX_ENVS   CONFIG_EXEC_ENVS
            #define EXEC_POOL_SIZE  CONFIG_EXEC_POOL
            typedef struct {
                char kname[PATH_MAX];
                char bin_path[PATH_MAX];
                char resolved_canon[PATH_MAX];
                const char* kargv[EXEC_MAX_ARGS + 1];
                const char* kenvp[EXEC_MAX_ENVS + 1];
                char pool[EXEC_POOL_SIZE];
                uint32_t pool_pos;
            } exec_params_t;

            exec_params_t* ep = (exec_params_t*) kmalloc(sizeof(exec_params_t));
            if (!ep) {
                regs->eax = (uint32_t) -ENOMEM;
                break;
            }
            ep->pool_pos = 0;

            int ki = 0;
            while (name[ki] && ki < PATH_MAX - 1) {
                ep->kname[ki] = name[ki];
                ki++;
            }
            ep->kname[ki] = '\0';
            ep->resolved_canon[0] = '\0';

            vnode_t* vn = 0;
            int has_slash = 0;
            for (int k = 0; ep->kname[k]; k++) {
                if (ep->kname[k] == '/') {
                    has_slash = 1;
                    break;
                }
            }
            if (vfs_resolve_path_ex(ep->kname, me->cwd, &vn, 1, ep->resolved_canon, sizeof(ep->resolved_canon)) != 0 || !vn) {
                if (has_slash) {
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOENT;
                    break;
                }
                ep->bin_path[0] = '/'; ep->bin_path[1] = 'b'; ep->bin_path[2] = 'i'; ep->bin_path[3] = 'n'; ep->bin_path[4] = '/';
                int l = 0;
                while (ep->kname[l] && l < PATH_MAX - 6) {
                    ep->bin_path[5 + l] = ep->kname[l];
                    l++;
                }
                ep->bin_path[5 + l] = '\0';
                if (vfs_resolve_path_ex(ep->bin_path, me->cwd, &vn, 1, ep->resolved_canon, sizeof(ep->resolved_canon)) != 0 || !vn) {
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOENT;
                    break;
                }
            }

            if (me->agent_id > 0 && ep->resolved_canon[0]) {
                int aerr = agent_check_access(me, CAP_EXEC, ep->resolved_canon, "exec");
                if (aerr < 0) {
                    vnode_unref(vn);
                    kfree(ep);
                    regs->eax = (uint32_t) aerr;
                    break;
                }
            }

            /* Copy arguments from user space into flat string pool before tearing down address space */
            int argc = 0;
            if (uargv) {
                int bad = 0;
                while (argc < EXEC_MAX_ARGS) {
                    if (validate_user_buffer(&uargv[argc], sizeof(char*), 0) != 0) {
                        bad = -EFAULT; break;
                    }
                    const char* uarg = uargv[argc];
                    if (!uarg) break;
                    int verr = validate_user_string_max(uarg, 32768);
                    if (verr != 0) {
                        bad = verr; break;
                    }
                    char* dst = ep->pool + ep->pool_pos;
                    uint32_t avail = (ep->pool_pos < EXEC_POOL_SIZE) ? (EXEC_POOL_SIZE - ep->pool_pos) : 0;
                    if (avail < 2) { bad = -E2BIG; break; }
                    uint32_t j = 0;
                    while (uarg[j] && j + 1 < avail) {
                        dst[j] = uarg[j];
                        j++;
                    }
                    if (uarg[j] != '\0') { bad = -E2BIG; break; }
                    dst[j] = '\0';
                    ep->kargv[argc] = dst;
                    ep->pool_pos += j + 1;
                    argc++;
                }
                if (bad) {
                    vnode_unref(vn);
                    kfree(ep);
                    regs->eax = (uint64_t) bad;
                    break;
                }
            }
            if (argc == 0) {
                char* dst = ep->pool + ep->pool_pos;
                uint32_t j = 0;
                while (ep->kname[j] && ep->pool_pos + j + 1 < EXEC_POOL_SIZE) {
                    dst[j] = ep->kname[j];
                    j++;
                }
                dst[j] = '\0';
                ep->kargv[0] = dst;
                ep->pool_pos += j + 1;
                argc = 1;
            }
            ep->kargv[argc] = 0;

            /* Copy environment variables from user space if provided, or default */
            int envc = 0;
            static const char* const default_env[5] = {
                "HOME=/",
                "PWD=/",
                "USER=root",
                "PATH=/bin:/usr/bin:/",
                0
            };

            if (uenvp) {
                int bad = 0;
                int uenv_idx = 0;
                while (envc < EXEC_MAX_ENVS && uenv_idx < EXEC_MAX_ENVS * 2) {
                    if (validate_user_buffer(&uenvp[uenv_idx], sizeof(char*), 0) != 0) {
                        bad = -EFAULT; break;
                    }
                    const char* uenv = uenvp[uenv_idx++];
                    if (!uenv) break;
                    int verr = validate_user_string_max(uenv, 32768);
                    if (verr != 0) {
                        bad = verr; break;
                    }
                    char* dst = ep->pool + ep->pool_pos;
                    uint32_t avail = (ep->pool_pos < EXEC_POOL_SIZE) ? (EXEC_POOL_SIZE - ep->pool_pos) : 0;
                    if (avail < 2) { bad = -E2BIG; break; }
                    uint32_t j = 0;
                    while (uenv[j] && j + 1 < avail) {
                        dst[j] = uenv[j];
                        j++;
                    }
                    if (uenv[j] != '\0') { bad = -E2BIG; break; }
                    dst[j] = '\0';
                    /* Confined agents ignore LD_PRELOAD and LD_LIBRARY_PATH (defense-in-depth with AT_SECURE=1) */
                    if (me->agent_id > 0 && is_restricted_ld_env(dst)) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "execve stripped LD_PRELOAD/LD_LIBRARY_PATH");
                        continue;
                    }
                    ep->kenvp[envc] = dst;
                    ep->pool_pos += j + 1;
                    envc++;
                }
                if (bad) {
                    vnode_unref(vn);
                    kfree(ep);
                    regs->eax = (uint64_t) bad;
                    break;
                }
                ep->kenvp[envc] = 0;
            } else {
                for (int i = 0; default_env[i]; i++) {
                    ep->kenvp[i] = default_env[i];
                    envc++;
                }
                ep->kenvp[envc] = 0;
            }

            if (vn->size == 0) {
                vnode_unref(vn);
                kfree(ep);
                regs->eax = (uint32_t) -ENOEXEC;
                break;
            }

            /* Read only ELF headers/phdrs/PT_INTERP (segments are demand-paged!) */
            uint32_t hdr_read_sz = (vn->size > CONFIG_EXEC_HEADER) ? CONFIG_EXEC_HEADER : vn->size;
            uint32_t alloc_size = ((hdr_read_sz + 511U) / 512U) * 512U;
            uint8_t* buf = (uint8_t*) kmalloc(alloc_size);
            if (!buf) {
                vnode_unref(vn);
                kfree(ep);
                regs->eax = (uint32_t) -ENOMEM;
                break;
            }


            int n = vn->ops->read(vn, 0, buf, hdr_read_sz);


            if (n <= 0) {
                vnode_unref(vn);
                kfree(buf);
                kfree(ep);
                regs->eax = (uint32_t) -EIO;
                break;
            }

            /* Support #! shebang scripts */
            if (n >= 4 && buf[0] == '#' && buf[1] == '!') {
                int p = 2;
                while (p < n && (buf[p] == ' ' || buf[p] == '\t')) p++;
                char interp[128];
                int il = 0;
                while (p < n && buf[p] != '\n' && buf[p] != '\r' && buf[p] != ' ' && buf[p] != '\t' && il < 127) {
                    interp[il++] = (char)buf[p++];
                }
                interp[il] = '\0';
                kfree(buf);
                vnode_unref(vn);
                vn = 0;
                if (il == 0 || vfs_resolve_path_ex(interp, me->cwd, &vn, 1, ep->resolved_canon, sizeof(ep->resolved_canon)) != 0 || !vn) {
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOENT;
                    break;
                }
#ifndef MYOS_MUTATE_SHEBANG
                if (me->agent_id > 0 && ep->resolved_canon[0]) {
                    int aerr = agent_check_access(me, CAP_EXEC, ep->resolved_canon, "exec_interp");
                    if (aerr < 0) {
                        vnode_unref(vn);
                        kfree(ep);
                        regs->eax = (uint32_t) aerr;
                        break;
                    }
                }
#endif
                if (argc < EXEC_MAX_ARGS - 1) {
                    for (int a = argc; a >= 1; a--) {
                        ep->kargv[a] = ep->kargv[a - 1];
                    }
                    ep->kargv[1] = ep->kname;
                    char* idst = ep->pool + ep->pool_pos;
                    uint32_t ilen = 0;
                    while (interp[ilen] && ep->pool_pos + ilen + 1 < EXEC_POOL_SIZE) {
                        idst[ilen] = interp[ilen];
                        ilen++;
                    }
                    idst[ilen] = '\0';
                    ep->pool_pos += ilen + 1;
                    ep->kargv[0] = idst;
                    argc++;
                    ep->kargv[argc] = 0;
                }
                hdr_read_sz = (vn->size > CONFIG_EXEC_HEADER) ? CONFIG_EXEC_HEADER : vn->size;
                alloc_size = ((hdr_read_sz + 511U) / 512U) * 512U;
                buf = (uint8_t*) kmalloc(alloc_size);
                if (!buf) {
                    vnode_unref(vn);
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOMEM;
                    break;
                }
                n = vn->ops->read(vn, 0, buf, hdr_read_sz);
                if (n <= 0) {
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -EIO;
                    break;
                }
            }

            /* Inspect ELF64 header/segments and check for PT_INTERP dynamic linker */
            char interp_path[256];
            interp_path[0] = '\0';
            int inspect_res = elf_inspect_image(buf, (uint64_t)n, (uint64_t)vn->size, 1, interp_path, sizeof(interp_path));
            if (inspect_res < 0) {
                vnode_unref(vn);
                kfree(buf);
                kfree(ep);
                regs->eax = (uint32_t) -ENOEXEC;
                break;
            }

            vnode_t* interp_vn = NULL;
            uint8_t* interp_buf = NULL;
            uint32_t interp_size = 0;
            char interp_canon[PATH_MAX];
            interp_canon[0] = '\0';

            if (inspect_res == 1) {
                if (vfs_resolve_path_ex(interp_path, "/", &interp_vn, 1, interp_canon, sizeof(interp_canon)) != 0 || !interp_vn) {
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOENT;
                    break;
                }
                if (interp_vn == vn) {
                    /* Interpreter pointing at itself -> reject */
                    vnode_unref(interp_vn);
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOEXEC;
                    break;
                }
#ifndef MYOS_MUTATE_PT_INTERP
                if (me->agent_id > 0) {
                    const char* ip_check = interp_canon[0] ? interp_canon : interp_path;
                    int aerr = agent_check_access(me, CAP_EXEC, ip_check, "exec_pt_interp");
                    if (aerr < 0) {
                        vnode_unref(interp_vn);
                        vnode_unref(vn);
                        kfree(buf);
                        kfree(ep);
                        regs->eax = (uint32_t) aerr;
                        break;
                    }
                    aerr = agent_check_access(me, CAP_FS_READ, ip_check, "read_pt_interp");
                    if (aerr < 0) {
                        vnode_unref(interp_vn);
                        vnode_unref(vn);
                        kfree(buf);
                        kfree(ep);
                        regs->eax = (uint32_t) aerr;
                        break;
                    }
                }
#endif
                if (interp_vn->size == 0 || !interp_vn->ops || !interp_vn->ops->read) {
                    vnode_unref(interp_vn);
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOEXEC;
                    break;
                }
                uint32_t ihdr_sz = (interp_vn->size > CONFIG_EXEC_HEADER) ? CONFIG_EXEC_HEADER : interp_vn->size;
                uint32_t ialloc = ((ihdr_sz + 511U) / 512U) * 512U;
                interp_buf = (uint8_t*) kmalloc(ialloc);
                if (!interp_buf) {
                    vnode_unref(interp_vn);
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOMEM;
                    break;
                }
                int in_n = interp_vn->ops->read(interp_vn, 0, interp_buf, ihdr_sz);
                if (in_n <= 0) {
                    kfree(interp_buf);
                    vnode_unref(interp_vn);
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -EIO;
                    break;
                }
                interp_size = (uint32_t) in_n;
                /* Interpreter must itself be a valid static/PIE ELF64 with NO PT_INTERP */
                if (elf_inspect_image(interp_buf, interp_size, (uint64_t)interp_vn->size, 0, NULL, 0) != 0) {
                    kfree(interp_buf);
                    vnode_unref(interp_vn);
                    vnode_unref(vn);
                    kfree(buf);
                    kfree(ep);
                    regs->eax = (uint32_t) -ENOEXEC;
                    break;
                }
            }

            address_space_t new_as = vmm_create_address_space(me->agent_id);
            if (!new_as.pml4) {
                if (interp_buf) kfree(interp_buf);
                if (interp_vn) vnode_unref(interp_vn);
                vnode_unref(vn);
                kfree(buf);
                kfree(ep);
                regs->eax = (uint64_t) -ENOMEM;
                break;
            }

            me = scheduler_current();
            me->aslr_mmap_offset  = ((uint64_t)(random_u32() & 0x1FFFFULL)) << 12;
            me->aslr_stack_offset = (((uint64_t)(random_u32() & 0x7FFULL)) << 12) | (((uint64_t)(random_u32() & 0x1FULL)) << 4);
            me->aslr_brk_offset   = ((uint64_t)(random_u32() & 0x1FFFFULL)) << 12;
            me->aslr_pie_offset   = ((uint64_t)(random_u32() & 0x3FFFFULL)) << 12;
            uint64_t entry, stack_top;
            vma_t* new_vmas = NULL;
            const char* main_canon_path = ep->resolved_canon[0] ? ep->resolved_canon : ep->kname;
            const char* ip_final = interp_canon[0] ? interp_canon : interp_path;
            if (elf_load_into_ex(buf, (uint32_t) n, (uint64_t)vn->size, vn, main_canon_path,
                                 interp_buf, interp_size, interp_vn ? (uint64_t)interp_vn->size : 0,
                                 interp_vn, interp_vn ? ip_final : NULL,
                                 me, &new_as, argc, ep->kargv, envc, ep->kenvp, &entry, &stack_top, &new_vmas) != 0) {
                if (interp_buf) kfree(interp_buf);
                if (interp_vn) vnode_unref(interp_vn);
                vnode_unref(vn);
                kfree(buf);
                vmm_destroy_address_space(&new_as);
                kfree(ep);
                regs->eax = (uint32_t) (pmm_can_allocate(4) ? -ENOEXEC : -ENOMEM);
                break;
            }
            if (interp_buf) kfree(interp_buf);
            if (interp_vn) vnode_unref(interp_vn);
            vnode_unref(vn);
            kfree(buf);

            /* The new image is complete: from here on nothing can fail */
            me->fs_base = 0;
            me->gs_base = 0;
            me->clear_child_tid = 0;



            serial_printf("[exec] %s (pid %d)\n", ep->kname, me->pid);

            /* Close file descriptors marked with FD_CLOEXEC */
            for (int fd = 0; fd < MAX_FDS; fd++) {
                if (me->fds[fd] && (me->fd_flags[fd] & FD_CLOEXEC)) {
                    open_file_t* of = me->fds[fd];
                    me->fds[fd] = 0;
                    me->fd_flags[fd] = 0;
                    vfs_close(of);
                }
            }

            if (me->group && me->group->num_threads > 1) {
                for (int i = 0; i < MAX_PROCESSES; i++) {
                    process_t* other = process_table_entry(i);
                    if (other && other != me && other->group == me->group && other->state != PROC_UNUSED && other->state != PROC_ZOMBIE) {
                        futex_handle_thread_exit(other);
                        if (other->clear_child_tid) {
                            int zero = 0;
                            if (copy_to_user(other->clear_child_tid, &zero, sizeof(int)) == 0) {
                                futex_wake((uint32_t*)other->clear_child_tid, 1, 0xFFFFFFFF);
                            }
                            other->clear_child_tid = 0;
                        }
                        if (other->agent_id > 0) agent_thread_exited(other->agent_id);
                        if (other->kernel_stack_base) {
                            other->kernel_stack_base = 0; /* first: see kstack_get_hwm */
                            kstack_free(other->kstack_slot);
                        }
                        other->state = PROC_UNUSED;
                    }
                }
                me->group->num_threads = 1;
                me->group->ref_count = 1;
                me->tid = me->pid;
            }

            /* Change both together: other processes may look for pages to share */
            uint64_t swap_flags = irq_save();
            vma_t* old_vmas = vma_head(me);
            address_space_t old_as = me->as;
            me->vma_list = new_vmas;
            me->as = new_as;
            me->entry_point = entry;
            me->user_stack_top = stack_top;
            me->heap_end = HEAP_BASE + me->aslr_brk_offset;
            me->heap_mapped_up_to = me->heap_end;
            if (me->group) {
                me->group->as = new_as;
                me->group->vma_list = new_vmas;
                me->group->heap_end = me->heap_end;
                me->group->heap_mapped_up_to = me->heap_mapped_up_to;
                me->group->was_threaded = 0;
            }
            irq_restore(swap_flags);
            vma_free_list(old_vmas);

            const char* ex_src = ep->resolved_canon[0] ? ep->resolved_canon : ep->kname;
            int exi = 0;
            while (ex_src[exi] && exi < 255) { me->exe_path[exi] = ex_src[exi]; exi++; }
            me->exe_path[exi] = '\0';

            const char* base = ep->kname;
            for (int k = 0; ep->kname[k]; k++) {
                if (ep->kname[k] == '/') base = &ep->kname[k + 1];
            }
            int i = 0; for (; base[i] && i < 31; i++) me->name[i] = base[i]; me->name[i] = '\0';
            kfree(ep);

            for (int sig = 1; sig < NSIG; sig++) {
                if (me->sig_actions[sig].sa_handler != SIG_IGN) {
                    me->sig_actions[sig].sa_handler = SIG_DFL;
                    me->sig_actions[sig].sa_mask = 0;
                    me->sig_actions[sig].sa_flags = 0;
                    me->sig_actions[sig].sa_restorer = 0;
                }
            }
            wrmsr64(MSR_FS_BASE, 0);

            vmm_switch(&me->as);
            vmm_destroy_address_space(&old_as);

            fpu_init_proc(me);
            fpu_restore(me);

            enter_usermode(entry, stack_top); /* never returns */
            break;
        }

        case SYS_WAITPID: {
            int pid = (int) regs->ebx;
            int* user_status = (int*) regs->ecx;
            int options = (int) regs->edx;

            if (user_status) {
                int err = validate_user_buffer(user_status, sizeof(int), 1);
                if (err != 0) {
                    regs->eax = (uint32_t) err;
                    break;
                }
            }

            process_t* me = scheduler_current();

            for (;;) {
                STRESS_PREEMPT("waitpid_before_scan", 8);
                uint64_t wf = irq_save();
                int has_children = 0;
                process_t* zombie = 0;
                process_t* stopped_child = 0;

                for (int i = 0; i < MAX_PROCESSES; i++) {
                    process_t* child = process_table_entry(i);
                    if (!child || child->state == PROC_UNUSED) continue;
                    if (child->ppid != me->pid) continue;
                    if (child->tid != child->pid) continue; /* waitpid reaps thread-group leaders only */

                    int matches = 0;
                    if (pid == -1) {
                        matches = 1;
                    } else if (pid > 0) {
                        matches = (child->pid == pid);
                    } else if (pid == 0) {
                        matches = (child->pgid == me->pgid);
                    } else /* pid < -1 */ {
                        matches = (child->pgid == -pid);
                    }

                    if (matches) {
                        has_children = 1;
                        if (child->state == PROC_ZOMBIE) {
                            zombie = child;
                            break;
                        }
                        if ((options & 2 /* WUNTRACED */) && child->is_stopped && !child->stopped_reported) {
                            stopped_child = child;
                            break;
                        }
                    }
                }

                if (!has_children) {
                    irq_restore(wf);
                    regs->eax = (uint32_t) -ECHILD;
                    break;
                }

                if (stopped_child) {
                    stopped_child->stopped_reported = 1;
                    int spid = stopped_child->pid;
                    int ssig = stopped_child->stop_sig;
                    irq_restore(wf);
                    if (user_status) {
                        *user_status = (ssig << 8) | 0x7F;
                    }
                    regs->eax = (uint32_t) spid;
                    break;
                }

                if (zombie) {
                    int reaped_pid = zombie->pid;
                    int exit_code = zombie->exit_code;
                    int sig = zombie->term_sig;
                    zombie->ppid = -1; /* it is ours: no other thread that waits finds it any more */
                    irq_restore(wf);
                    if (user_status) {
                        if (sig == 0 && exit_code >= 128 && exit_code < 160) {
                            sig = exit_code - 128;
                        }
                        *user_status = (sig != 0) ? (sig & 0x7f) : ((exit_code & 0xff) << 8);
                    }
                    process_destroy(zombie);
                    regs->eax = (uint32_t) reaped_pid;
                    break;
                }

                if (options & WNOHANG) {
                    irq_restore(wf);
                    regs->eax = 0;
                    break;
                }

                if (signal_has_deliverable(me)) {
                    irq_restore(wf);
                    regs->eax = (uint32_t) -EINTR;
                    break;
                }

                scheduler_sleep_waitpid_irq(pid, wf);
            }
            break;
        }

        case SYS_BRK: {
            uint64_t new_break = (uint64_t) regs->ebx;
            process_t* me = scheduler_current();
            uint64_t heap_base = HEAP_BASE + me->aslr_brk_offset;
            uint64_t cur_break = me->heap_end;
            if (cur_break < heap_base) cur_break = heap_base;

            /* Linux brk(0) returns current break */
            if (new_break == 0 || new_break == cur_break) {
                regs->eax = cur_break;
                break;
            }

            if (new_break < heap_base || new_break > (heap_base + 2ULL * 1024ULL * 1024ULL * 1024ULL)) {
                /* Failure: return current break unchanged */
                regs->eax = cur_break;
                break;
            }

            if (new_break < cur_break) {
                /* Shrinking: unmap pages above new_break */
                uint64_t old_page = (cur_break + 4095ULL) & ~4095ULL;
                uint64_t new_page = (new_break + 4095ULL) & ~4095ULL;
                for (uint64_t va = new_page; va < old_page; va += 4096) {
                    vmm_unmap_user_page(&me->as, va);
                }
            } else if (new_break > cur_break && me->agent_id > 0) {
                uint64_t old_page = (cur_break + 4095ULL) & ~4095ULL;
                uint64_t new_page = (new_break + 4095ULL) & ~4095ULL;
                if (new_page > old_page) {
                    uint64_t add_pages = (new_page - old_page) >> 12;
                    if (add_pages > 0xFFFFFFFFULL || !agent_check_mem(me->agent_id, (uint32_t)add_pages)) {
                        regs->eax = cur_break;
                        break;
                    }
                }
            }

            me->heap_end = new_break;
            vma_set_heap_end(me, (new_break + 4095ULL) & ~4095ULL);
            regs->eax = new_break;
            break;
        }

        case SYS_SYNC:
        case __NR_fdatasync:
        case 162: /* __NR_sync */ {
            int src = filesystem_sync_all(); /* first: loop devices write into the root file system */
            int brc = bcache_sync();
            regs->eax = (uint32_t) (brc != 0 ? brc : src);
            break;
        }

        case __NR_readv: {
            int fd = (int) regs->ebx;
            const struct iovec* uiov = (const struct iovec*) regs->ecx;
            int iovcnt = (int) regs->edx;
            if (iovcnt < 0 || iovcnt > 1024) { regs->eax = (uint32_t) -EINVAL; break; }
            if (iovcnt == 0) { regs->eax = 0; break; }
            int err = validate_user_buffer(uiov, (uint64_t)iovcnt * sizeof(struct iovec), 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            int64_t total = 0;
            for (int i = 0; i < iovcnt; i++) {
                if (uiov[i].iov_len == 0) continue;
                err = validate_user_buffer(uiov[i].iov_base, uiov[i].iov_len, 1);
                if (err != 0) {
                    if (total == 0) total = err;
                    break;
                }
                int n = vfs_read(me->fds[fd], uiov[i].iov_base, (uint32_t)uiov[i].iov_len);
                if (n < 0) {
                    if (total == 0) total = n;
                    break;
                }
                total += n;
                if ((size_t)n < uiov[i].iov_len) break;
            }
            regs->eax = (uint64_t) total;
            break;
        }

        case __NR_writev: {
            int fd = (int) regs->ebx;
            const struct iovec* uiov = (const struct iovec*) regs->ecx;
            int iovcnt = (int) regs->edx;
            if (iovcnt < 0 || iovcnt > 1024) { regs->eax = (uint32_t) -EINVAL; break; }
            if (iovcnt == 0) { regs->eax = 0; break; }
            int err = validate_user_buffer(uiov, (uint64_t)iovcnt * sizeof(struct iovec), 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            int64_t total = 0;
            for (int i = 0; i < iovcnt; i++) {
                if (uiov[i].iov_len == 0) continue;
                err = validate_user_buffer(uiov[i].iov_base, uiov[i].iov_len, 0);
                if (err != 0) {
                    if (total == 0) total = err;
                    break;
                }
                int n = vfs_write(me->fds[fd], uiov[i].iov_base, (uint32_t)uiov[i].iov_len);
                if (n < 0) {
                    if (total == 0) total = n;
                    break;
                }
                total += n;
                if ((size_t)n < uiov[i].iov_len) break;
            }
            regs->eax = (uint64_t) total;
            break;
        }

        case __NR_pread64: {
            int fd = (int) regs->ebx;
            void* buf = (void*) regs->ecx;
            uint32_t count = (uint32_t) regs->edx;
            int64_t pos = (int64_t) regs->esi;
            if (pos < 0) { regs->eax = (uint32_t) -EINVAL; break; }
            int err = validate_user_buffer(buf, count, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) { regs->eax = (uint32_t) -EBADF; break; }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_VNODE || !of->vnode) { regs->eax = (uint32_t) -ESPIPE; break; }
            uint64_t old_off = of->offset;
            of->offset = (uint64_t) pos;
            int n = vfs_read(of, buf, count);
            of->offset = old_off;
            regs->eax = (uint32_t) n;
            break;
        }

        case __NR_pwrite64: {
            int fd = (int) regs->ebx;
            const void* buf = (const void*) regs->ecx;
            uint32_t count = (uint32_t) regs->edx;
            int64_t pos = (int64_t) regs->esi;
            if (pos < 0) { regs->eax = (uint32_t) -EINVAL; break; }
            int err = validate_user_buffer(buf, count, 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) { regs->eax = (uint32_t) -EBADF; break; }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_VNODE || !of->vnode) { regs->eax = (uint32_t) -ESPIPE; break; }
            uint64_t old_off = of->offset;
            of->offset = (uint64_t) pos;
            int n = vfs_write(of, buf, count);
            of->offset = old_off;
            regs->eax = (uint32_t) n;
            break;
        }

        case __NR_sendfile: {
            int out_fd = (int) regs->ebx;
            int in_fd = (int) regs->ecx;
            int64_t* offset_ptr = (int64_t*) regs->edx;
            uint32_t count = (uint32_t) regs->esi;
            process_t* me = scheduler_current();
            if (out_fd < 0 || out_fd >= MAX_FDS || !me->fds[out_fd] ||
                in_fd < 0 || in_fd >= MAX_FDS || !me->fds[in_fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            if (offset_ptr) {
                int err = validate_user_buffer(offset_ptr, sizeof(int64_t), 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
            }
            uint8_t kbuf[512];
            uint32_t total = 0;
            int problem = 0; /* reported only if nothing was copied; otherwise the next call meets it again */
            uint64_t saved_off = me->fds[in_fd]->offset;
            if (offset_ptr) {
                int64_t from = *offset_ptr;
                if (from < 0) { regs->eax = (uint32_t) -EINVAL; break; }
                me->fds[in_fd]->offset = (uint64_t) from;
            }
            while (total < count) {
                uint32_t chunk = (count - total > sizeof(kbuf)) ? sizeof(kbuf) : (count - total);
                int r = vfs_read(me->fds[in_fd], kbuf, chunk);
                if (r <= 0) { problem = r; break; }
                int w = vfs_write(me->fds[out_fd], kbuf, (uint32_t)r);
                if (w < r) me->fds[in_fd]->offset -= (uint32_t)(w > 0 ? r - w : r); /* what was not written is not used up */
                if (w <= 0) { problem = w; break; }
                total += (uint32_t)w;
                if (w < r) break;
            }
            if (offset_ptr) {
                *offset_ptr = (int64_t)me->fds[in_fd]->offset;
                me->fds[in_fd]->offset = saved_off;
            }
            regs->eax = total ? total : (uint32_t) problem;
            break;
        }

        case SYS_LSEEK: {
            int fd = (int) regs->ebx;
            int64_t offset = (int64_t) regs->ecx;
            int whence = (int) regs->edx;

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint64_t) -EBADF;
                break;
            }

            int64_t ret = vfs_lseek(me->fds[fd], offset, whence);
            regs->eax = (uint64_t) ret;
            break;
        }

        case SYS_STAT: {
            const char* path = (const char*) regs->ebx;
            struct linux_stat64* u_ls = (struct linux_stat64*) regs->ecx;
            regs->eax = (uint32_t) do_sys_statat(AT_FDCWD, path, u_ls, 0);
            break;
        }

        case __NR_lstat: {
            const char* path = (const char*) regs->ebx;
            struct linux_stat64* u_ls = (struct linux_stat64*) regs->ecx;
            regs->eax = (uint32_t) do_sys_statat(AT_FDCWD, path, u_ls, AT_SYMLINK_NOFOLLOW);
            break;
        }

        case SYS_NEWFSTATAT: {
            int dirfd = (int) regs->ebx;
            const char* path = (const char*) regs->ecx;
            struct linux_stat64* u_ls = (struct linux_stat64*) regs->edx;
            int flags = (int) regs->esi;
            regs->eax = (uint32_t) do_sys_statat(dirfd, path, u_ls, flags);
            break;
        }

        case SYS_FSTAT: {
            int fd = (int) regs->ebx;
            struct linux_stat64* u_ls = (struct linux_stat64*) regs->ecx;
            regs->eax = (uint32_t) do_sys_fstat(fd, u_ls);
            break;
        }

        case __NR_statx: {
            regs->eax = (uint32_t) -ENOSYS;
            break;
        }

        case SYS_TRUNCATE: {
            const char* path = (const char*) regs->ebx;
            int64_t length = (int64_t) regs->ecx;

            if (length < 0) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            int err = validate_user_string(path);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            char full_path[PATH_MAX];
            vfs_path_canonical(path, me->cwd, full_path, sizeof(full_path));
#ifndef MYOS_MUTATE_CAPS
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, full_path, "truncate");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
#endif

            vnode_t* vn = 0;
            char resolved_canon[PATH_MAX];
            resolved_canon[0] = '\0';
            int ret = vfs_resolve_path_ex(path, me->cwd, &vn, 1, resolved_canon, sizeof(resolved_canon));
            if (ret != 0 || !vn) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }

#ifndef MYOS_MUTATE_CAPS
            if (me->agent_id > 0 && resolved_canon[0]) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, resolved_canon, "truncate");
                if (aerr < 0) {
                    vnode_unref(vn);
                    regs->eax = (uint32_t) aerr;
                    break;
                }
            }
#endif

            ret = vfs_truncate(vn, (uint64_t) length);
            vnode_unref(vn);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_FTRUNCATE: {
            int fd = (int) regs->ebx;
            int64_t length = (int64_t) regs->ecx;

            if (length < 0) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }

            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_VNODE || !of->vnode) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            int acc = of->flags & (O_WRONLY | O_RDWR);
            if (!acc) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
#ifndef MYOS_MUTATE_FTRUNCATE
            if (me->agent_id > 0 && of->path[0]) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, of->path, "ftruncate");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
#endif

            int ret = vfs_truncate(of->vnode, (uint64_t) length);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_GETDENTS:
        case __NR_getdents: {
            int fd = (int) regs->ebx;
            void* dirp = (void*) regs->ecx;
            uint32_t count = (uint32_t) regs->edx;

            if (count < 24) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            int err = validate_user_buffer(dirp, count, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }

            uint32_t bytes_written = 0;
            uint8_t* u_buf = (uint8_t*) dirp;

            while (bytes_written < count) {
                struct dirent k_ent;
                memset(&k_ent, 0, sizeof(k_ent));
                uint64_t prev_off = me->fds[fd]->offset;
                int ret = vfs_readdir(me->fds[fd], &k_ent);
                if (ret <= 0) {
                    if (ret < 0 && bytes_written == 0) {
                        regs->eax = (uint32_t) ret;
                        break;
                    }
                    regs->eax = bytes_written;
                    break;
                }

                if (me->agent_id > 0) {
                    char child_canon[PATH_MAX];
                    const char* base_p = me->fds[fd]->path[0] ? me->fds[fd]->path : me->cwd;
                    vfs_path_canonical(k_ent.d_name, base_p, child_canon, sizeof(child_canon));
                    if (agent_check_access(me, CAP_FS_READ, child_canon, "getdents") != 0) {
                        continue; /* Skip entry outside caps: listing must not leak names outside caps */
                    }
                }

                size_t name_len = kstrlen(k_ent.d_name);
                uint16_t reclen = (uint16_t)(((19 + name_len + 1) + 7) & ~7);
                if (bytes_written + reclen > count) {
                    if (bytes_written == 0) {
                        regs->eax = (uint32_t) -EINVAL;
                    } else {
                        me->fds[fd]->offset = prev_off;
                        regs->eax = bytes_written;
                    }
                    break;
                }

                uint8_t dtype = (k_ent.d_type == 2) ? 4 : 8; /* DT_DIR = 4, DT_REG = 8 */
                if (k_ent.d_link == 1) dtype = 10; /* DT_LNK = 10 */
                if (dtype == 8 && k_ent.d_link == 0 && me->fds[fd]->vnode && me->fds[fd]->vnode->ops && me->fds[fd]->vnode->ops->lookup) {
                    vnode_t* ch_vn = 0;
                    if (me->fds[fd]->vnode->ops->lookup(me->fds[fd]->vnode, k_ent.d_name, &ch_vn) == 0 && ch_vn) {
                        if (vfs_is_symlink(ch_vn, 0, 0) > 0) dtype = 10;
                        vnode_unref(ch_vn);
                    }
                }

                uint8_t rec_buf[512];
                memset(rec_buf, 0, reclen);
                struct linux_dirent64* ld = (struct linux_dirent64*) rec_buf;
                ld->d_ino = k_ent.d_ino ? k_ent.d_ino : 1;
                ld->d_off = me->fds[fd]->offset;
                ld->d_reclen = reclen;
                ld->d_type = dtype;
                memcpy(ld->d_name, k_ent.d_name, name_len + 1);

                if (copy_to_user(u_buf + bytes_written, rec_buf, reclen) != 0) {
                    if (bytes_written == 0) regs->eax = (uint32_t) -EFAULT;
                    else {
                        me->fds[fd]->offset = prev_off;
                        regs->eax = bytes_written;
                    }
                    break;
                }

                bytes_written += reclen;
                regs->eax = bytes_written;
                break;
            }
            break;
        }

        case SYS_MKDIR:
        case __NR_mkdirat: {
            int dirfd = (regs->eax == __NR_mkdirat) ? (int) regs->ebx : AT_FDCWD;
            const char* path = (const char*) ((regs->eax == __NR_mkdirat) ? regs->ecx : regs->ebx);
            int mode = (int) ((regs->eax == __NR_mkdirat) ? regs->edx : regs->ecx);

            int err = validate_user_string(path);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            const char* base_cwd = me->cwd;
            err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char full_path[PATH_MAX];
            vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, full_path, "mkdir");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
            {
                vnode_t* existing = 0;
                if (vfs_resolve_path_ex(full_path, "/", &existing, 0, 0, 0) == 0 && existing) {
                    vnode_unref(existing);
                    regs->eax = (uint64_t) -EEXIST;
                    break;
                }
            }
            vnode_t* parent = 0;
            char child[NAME_MAX + 1];
            char parent_canon[PATH_MAX];
            parent_canon[0] = '\0';
            int ret = vfs_resolve_parent_ex(path, base_cwd, &parent, child, sizeof(child), parent_canon, sizeof(parent_canon));
            if (ret != 0 || !parent) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
            if (me->agent_id > 0 && parent_canon[0]) {
                char target_canon[PATH_MAX];
                vfs_path_canonical(child, parent_canon, target_canon, sizeof(target_canon));
                int aerr = agent_check_access(me, CAP_FS_WRITE, target_canon, "mkdir");
                if (aerr < 0) { vnode_unref(parent); regs->eax = (uint32_t) aerr; break; }
            }
            if (!parent->ops || !parent->ops->mkdir) {
                vnode_unref(parent);
                regs->eax = (uint32_t) -ENOSYS;
                break;
            }
            vnode_t* out = 0;
            ret = parent->ops->mkdir(parent, child, &out);
            vnode_unref(parent);
            if (ret == 0 && out && out->ops && out->ops->chmod) out->ops->chmod(out, (uint32_t) mode & 07777U & ~me->umask_val);
            if (out) vnode_unref(out);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_RMDIR:
        case SYS_UNLINK:
        case SYS_UNLINKAT: {
            int dirfd = (regs->eax == SYS_UNLINKAT) ? (int) regs->ebx : AT_FDCWD;
            const char* path = (const char*) ((regs->eax == SYS_UNLINKAT) ? regs->ecx : regs->ebx);
            int uflags = (regs->eax == SYS_UNLINKAT) ? (int) regs->edx : ((regs->eax == SYS_RMDIR) ? AT_REMOVEDIR : 0);

            int err = validate_user_string(path);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            const char* base_cwd = me->cwd;
            err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char full_path[PATH_MAX];
            vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, full_path, (uflags & AT_REMOVEDIR) ? "rmdir" : "unlink");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
            vnode_t* parent = 0;
            char child[NAME_MAX + 1];
            char parent_canon[PATH_MAX];
            parent_canon[0] = '\0';
            int ret = vfs_resolve_parent_ex(path, base_cwd, &parent, child, sizeof(child), parent_canon, sizeof(parent_canon));
            if (ret != 0 || !parent) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
            if (me->agent_id > 0 && parent_canon[0]) {
                char target_canon[PATH_MAX];
                vfs_path_canonical(child, parent_canon, target_canon, sizeof(target_canon));
                int aerr = agent_check_access(me, CAP_FS_WRITE, target_canon, (uflags & AT_REMOVEDIR) ? "rmdir" : "unlink");
                if (aerr < 0) { vnode_unref(parent); regs->eax = (uint32_t) aerr; break; }
            }
            if (uflags & AT_REMOVEDIR) {
                if (!parent->ops || !parent->ops->rmdir) {
                    vnode_unref(parent);
                    regs->eax = (uint32_t) -ENOSYS;
                    break;
                }
                ret = parent->ops->rmdir(parent, child);
            } else {
                if (!parent->ops || !parent->ops->unlink) {
                    vnode_unref(parent);
                    regs->eax = (uint32_t) -ENOSYS;
                    break;
                }
                ret = parent->ops->unlink(parent, child);
            }
            vnode_unref(parent);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_RENAME:
        case SYS_RENAMEAT:
        case SYS_RENAMEAT2: {
            int olddirfd = (regs->eax == SYS_RENAME) ? AT_FDCWD : (int) regs->ebx;
            const char* oldpath = (const char*) ((regs->eax == SYS_RENAME) ? regs->ebx : regs->ecx);
            int newdirfd = (regs->eax == SYS_RENAME) ? AT_FDCWD : (int) regs->edx;
            const char* newpath = (const char*) ((regs->eax == SYS_RENAME) ? regs->ecx : regs->esi);

            int err = validate_user_string(oldpath);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = validate_user_string(newpath);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            const char* old_base = me->cwd;
            const char* new_base = me->cwd;
            err = resolve_dirfd_base(me, olddirfd, oldpath, &old_base);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = resolve_dirfd_base(me, newdirfd, newpath, &new_base);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char old_full[PATH_MAX], new_full[PATH_MAX];
            vfs_path_canonical(oldpath, old_base, old_full, sizeof(old_full));
            vfs_path_canonical(newpath, new_base, new_full, sizeof(new_full));

#ifndef MYOS_MUTATE_RENAME_LINK
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, old_full, "rename_old");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
                aerr = agent_check_access(me, CAP_FS_WRITE, new_full, "rename_new");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
#endif
            vnode_t *old_parent = 0, *new_parent = 0;
            char old_child[NAME_MAX + 1], new_child[NAME_MAX + 1];
            char old_pcanon[PATH_MAX], new_pcanon[PATH_MAX];
            old_pcanon[0] = '\0'; new_pcanon[0] = '\0';
            int ret = vfs_resolve_parent_ex(oldpath, old_base, &old_parent, old_child, sizeof(old_child), old_pcanon, sizeof(old_pcanon));
            if (ret != 0 || !old_parent) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
            ret = vfs_resolve_parent_ex(newpath, new_base, &new_parent, new_child, sizeof(new_child), new_pcanon, sizeof(new_pcanon));
            if (ret != 0 || !new_parent) {
                vnode_unref(old_parent);
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
#ifndef MYOS_MUTATE_RENAME_LINK
            if (me->agent_id > 0) {
                if (old_pcanon[0]) {
                    char tc[PATH_MAX];
                    vfs_path_canonical(old_child, old_pcanon, tc, sizeof(tc));
                    int aerr = agent_check_access(me, CAP_FS_WRITE, tc, "rename_old");
                    if (aerr < 0) { vnode_unref(old_parent); vnode_unref(new_parent); regs->eax = (uint32_t) aerr; break; }
                }
                if (new_pcanon[0]) {
                    char tc[PATH_MAX];
                    vfs_path_canonical(new_child, new_pcanon, tc, sizeof(tc));
                    int aerr = agent_check_access(me, CAP_FS_WRITE, tc, "rename_new");
                    if (aerr < 0) { vnode_unref(old_parent); vnode_unref(new_parent); regs->eax = (uint32_t) aerr; break; }
                }
            }
#endif
            if (!old_parent->ops || !old_parent->ops->rename) {
                vnode_unref(old_parent);
                vnode_unref(new_parent);
                regs->eax = (uint32_t) -ENOSYS;
                break;
            }
            /* A driver can only make sense of its own directories */
            ret = old_parent->ops != new_parent->ops ? -EXDEV
                : old_parent->ops->rename(old_parent, old_child, new_parent, new_child);
            vnode_unref(old_parent);
            vnode_unref(new_parent);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_SYMLINK: {
            const char* target = (const char*) regs->ebx;
            const char* linkpath = (const char*) regs->ecx;
            regs->eax = (uint32_t) do_sys_symlinkat(target, AT_FDCWD, linkpath);
            break;
        }

        case SYS_SYMLINKAT: {
            const char* target = (const char*) regs->ebx;
            int newdirfd = (int) regs->ecx;
            const char* linkpath = (const char*) regs->edx;
            regs->eax = (uint32_t) do_sys_symlinkat(target, newdirfd, linkpath);
            break;
        }

        case SYS_READLINK: {
            const char* path = (const char*) regs->ebx;
            char* buf = (char*) regs->ecx;
            size_t bufsiz = (size_t) regs->edx;
            regs->eax = (uint32_t) do_sys_readlinkat(AT_FDCWD, path, buf, bufsiz);
            break;
        }

        case SYS_READLINKAT: {
            int dirfd = (int) regs->ebx;
            const char* path = (const char*) regs->ecx;
            char* buf = (char*) regs->edx;
            size_t bufsiz = (size_t) regs->esi;
            regs->eax = (uint32_t) do_sys_readlinkat(dirfd, path, buf, bufsiz);
            break;
        }

        case __NR_access:
        case SYS_FACCESSAT:
        case __NR_faccessat2: {
            int dirfd = (regs->eax == __NR_access) ? AT_FDCWD : (int) regs->ebx;
            const char* path = (const char*) ((regs->eax == __NR_access) ? regs->ebx : regs->ecx);
            int amode = (int) ((regs->eax == __NR_access) ? regs->ecx : regs->edx);

            int err = validate_user_string(path);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            const char* base_cwd = me->cwd;
            err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char full_path[PATH_MAX];
            vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));
            if (me->agent_id > 0) {
                uint32_t cap = (amode & 2 /* W_OK */) ? CAP_FS_WRITE : CAP_FS_READ;
                int aerr = agent_check_access(me, cap, full_path, "access");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }

            vnode_t* vn = 0;
            char resolved_canon[PATH_MAX];
            resolved_canon[0] = '\0';
            int ret = vfs_resolve_path_ex(path, base_cwd, &vn, 1, resolved_canon, sizeof(resolved_canon));
            if (ret != 0 || !vn) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
            vnode_unref(vn);
            if (me->agent_id > 0 && resolved_canon[0]) {
                uint32_t cap = (amode & 2 /* W_OK */) ? CAP_FS_WRITE : CAP_FS_READ;
                int aerr = agent_check_access(me, cap, resolved_canon, "access");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
            regs->eax = 0;
            break;
        }

        case SYS_CHMOD:
        case SYS_FCHMODAT:
        case SYS_CHOWN:
        case __NR_lchown:
        case __NR_fchownat:
        case SYS_UTIMENSAT: {
            int has_dirfd = (regs->eax == SYS_FCHMODAT || regs->eax == __NR_fchownat || regs->eax == SYS_UTIMENSAT);
            int dirfd = has_dirfd ? (int) regs->ebx : AT_FDCWD;
            const char* path = (const char*) (has_dirfd ? regs->ecx : regs->ebx);

            if (regs->eax == SYS_UTIMENSAT && !path) { /* futimens */
                vnode_t* fvn;
                int frc = fd_for_attributes(scheduler_current(), dirfd, CAP_FS_WRITE, "utimens", &fvn);
                if (frc == 0) {
                    frc = change_times(fvn, (const struct timespec*) regs->edx);
                    vnode_unref(fvn);
                }
                regs->eax = (uint64_t) (int64_t) (frc == -EOPNOTSUPP ? 0 : frc);
                break;
            }
            int err = validate_user_string(path);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            const char* base_cwd = me->cwd;
            err = resolve_dirfd_base(me, dirfd, path, &base_cwd);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char full_path[PATH_MAX];
            vfs_path_canonical(path, base_cwd, full_path, sizeof(full_path));
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, full_path, "chmod_chown");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
            vnode_t* vn = 0;
            char resolved_canon[PATH_MAX];
            resolved_canon[0] = '\0';
            int ret = vfs_resolve_path_ex(path, base_cwd, &vn, (regs->eax == __NR_lchown || (regs->eax == __NR_fchownat && (regs->edi & AT_SYMLINK_NOFOLLOW)) ||
                                                                  (regs->eax == SYS_UTIMENSAT && (regs->esi & AT_SYMLINK_NOFOLLOW))) ? 0 : 1, resolved_canon, sizeof(resolved_canon));
            if (ret != 0 || !vn) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
            if (me->agent_id > 0 && resolved_canon[0]) {
                int aerr = agent_check_access(me, CAP_FS_WRITE, resolved_canon, "chmod_chown");
                if (aerr < 0) {
                    vnode_unref(vn);
                    regs->eax = (uint32_t) aerr;
                    break;
                }
            }
            if (regs->eax == SYS_CHMOD || regs->eax == SYS_FCHMODAT) {
                uint32_t mode = (uint32_t) (regs->eax == SYS_FCHMODAT ? regs->edx : regs->ecx);
                if (tmpfs_is_tmpfs_vnode(vn)) {
                    tmpfs_chmod_vnode(vn, mode);
                } else if (vn->ops && vn->ops->chmod) {
                    ret = vn->ops->chmod(vn, mode);
                }
            } else if (regs->eax == SYS_UTIMENSAT) {
                ret = change_times(vn, (const struct timespec*) regs->edx);
            } else if (regs->eax == __NR_fchownat) {
                ret = change_owner(me, vn, (uint32_t) regs->edx, (uint32_t) regs->esi);
            } else {
                ret = change_owner(me, vn, (uint32_t) regs->ecx, (uint32_t) regs->edx);
            }
            vnode_unref(vn);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_FCHMOD:
        case __NR_fchown: {
            int fd = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (me->agent_id > 0) {
                if (of->type == OPEN_FILE_VNODE && of->path[0]) {
                    int aerr = agent_check_access(me, CAP_FS_WRITE, of->path, "fchmod_fchown");
                    if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
                }
            }
            if (regs->eax == SYS_FCHMOD && of->type == OPEN_FILE_VNODE && of->vnode && tmpfs_is_tmpfs_vnode(of->vnode)) {
                tmpfs_chmod_vnode(of->vnode, (uint32_t) regs->ecx);
            } else if (regs->eax == SYS_FCHMOD && of->type == OPEN_FILE_VNODE && of->vnode && of->vnode->ops && of->vnode->ops->chmod) {
                regs->eax = (uint32_t) of->vnode->ops->chmod(of->vnode, (uint32_t) regs->ecx);
                break;
            } else if (regs->eax == __NR_fchown && of->type == OPEN_FILE_VNODE && of->vnode) {
                regs->eax = (uint64_t) (int64_t) change_owner(me, of->vnode, (uint32_t) regs->ecx, (uint32_t) regs->edx);
                break;
            }
            regs->eax = 0;
            break;
        }

        /* path: set get list remove, l...: the link itself; f...: fd */
        case __NR_setxattr:
        case __NR_lsetxattr:
        case __NR_getxattr:
        case __NR_lgetxattr:
        case __NR_listxattr:
        case __NR_llistxattr:
        case __NR_removexattr:
        case __NR_lremovexattr: {
            process_t* me = scheduler_current();
            const uint32_t k = (uint32_t) regs->eax - __NR_setxattr, what = k / 3;
            const int change = what == 0 || what == 3;
            vnode_t* vn = 0;
            int64_t rc = file_for_attributes(me, AT_FDCWD, (const char*) regs->ebx, k % 3 == 0, change ? CAP_FS_WRITE : CAP_FS_READ, "xattr", &vn);
            if (rc == 0) {
                rc = what == 2 ? attributes(me, vn, 2, 0, (void*) regs->ecx, regs->edx, 0)
                               : attributes(me, vn, (int) what, (const char*) regs->ecx, (void*) regs->edx, regs->esi, (int) regs->edi);
                vnode_unref(vn);
            }
            regs->eax = (uint64_t) rc;
            break;
        }

        case __NR_fsetxattr:
        case __NR_fgetxattr:
        case __NR_flistxattr:
        case __NR_fremovexattr: {
            process_t* me = scheduler_current();
            const uint32_t what = ((uint32_t) regs->eax - __NR_setxattr) / 3;
            const int change = what == 0 || what == 3;
            vnode_t* vn = 0;
            int64_t rc = fd_for_attributes(me, (int) regs->ebx, change ? CAP_FS_WRITE : CAP_FS_READ, "fxattr", &vn); /* me->fds[fd] */
            if (rc == 0) {
                rc = what == 2 ? attributes(me, vn, 2, 0, (void*) regs->ecx, regs->edx, 0)
                               : attributes(me, vn, (int) what, (const char*) regs->ecx, (void*) regs->edx, regs->esi, (int) regs->edi);
                vnode_unref(vn);
            }
            regs->eax = (uint64_t) rc;
            break;
        }

        case SYS_UMASK: {
            process_t* me = scheduler_current();
            uint32_t old = me->umask_val;
            me->umask_val = (uint32_t) regs->ebx & 0777U;
            regs->eax = old;
            break;
        }

        case SYS_CHDIR: {
            const char* path = (const char*) regs->ebx;

            int err = validate_user_string(path);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            char full_path[PATH_MAX];
            vfs_path_canonical(path, me->cwd, full_path, sizeof(full_path));
#ifndef MYOS_MUTATE_CHDIR
            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_READ, full_path, "chdir");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }
#endif
            vnode_t* vn = 0;
            char resolved_canon[PATH_MAX];
            resolved_canon[0] = '\0';
            int ret = vfs_resolve_path_ex(path, me->cwd, &vn, 1, resolved_canon, sizeof(resolved_canon));
            if (ret != 0 || !vn) {
                regs->eax = (uint32_t) (ret ? ret : -ENOENT);
                break;
            }
#ifndef MYOS_MUTATE_CHDIR
            if (me->agent_id > 0 && resolved_canon[0]) {
                int aerr = agent_check_access(me, CAP_FS_READ, resolved_canon, "chdir");
                if (aerr < 0) {
                    vnode_unref(vn);
                    regs->eax = (uint32_t) aerr;
                    break;
                }
            }
#endif
            if (vn->type != VNODE_DIR) {
                vnode_unref(vn);
                regs->eax = (uint32_t) -ENOTDIR;
                break;
            }
            vnode_unref(vn);

            if (resolved_canon[0]) {
                int ci = 0;
                while (resolved_canon[ci] && ci < PATH_MAX - 1) {
                    me->cwd[ci] = resolved_canon[ci];
                    ci++;
                }
                me->cwd[ci] = '\0';
            } else {
                vfs_path_canonical(path, me->cwd, me->cwd, CONFIG_CWD_MAX);
            }
            regs->eax = 0;
            break;
        }

        case __NR_fchdir: {
            int fd = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_VNODE || !of->vnode || of->vnode->type != VNODE_DIR) {
                regs->eax = (uint32_t) -ENOTDIR;
                break;
            }
            if (of->path[0]) {
                int ci = 0;
                while (of->path[ci] && ci < PATH_MAX - 1) {
                    me->cwd[ci] = of->path[ci];
                    ci++;
                }
                me->cwd[ci] = '\0';
            }
            regs->eax = 0;
            break;
        }

        case SYS_GETCWD: {
            char* buf = (char*) regs->ebx;
            uint32_t size = regs->ecx;

            if (size == 0) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            int err = validate_user_buffer(buf, size, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            uint32_t len = 0;
            while (me->cwd[len]) len++;
            if (size < len + 1) {
                regs->eax = (uint32_t) -ERANGE;
                break;
            }
            for (uint32_t i = 0; i <= len; i++) {
                buf[i] = me->cwd[i];
            }
            regs->eax = (uint64_t) (uintptr_t) buf;
            break;
        }

        case SYS_DUP: {
            int fd = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            int new_fd = alloc_fd_slot_from(me, 0);
            if (new_fd < 0) {
                regs->eax = (uint32_t) new_fd;
                break;
            }
            me->fds[new_fd] = me->fds[fd];
            me->fd_flags[new_fd] = 0;
            open_file_ref(me->fds[new_fd]);
            regs->eax = (uint32_t) new_fd;
            break;
        }

        case SYS_DUP2:
        case SYS_DUP3: {
            int oldfd = (int) regs->ebx;
            int newfd = (int) regs->ecx;
            int dflags = (regs->eax == SYS_DUP3) ? (int) regs->edx : 0;
            if (regs->eax == SYS_DUP3 && (dflags & ~O_CLOEXEC)) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            process_t* me = scheduler_current();
            if (oldfd < 0 || oldfd >= MAX_FDS || !me->fds[oldfd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            uint32_t rlim = proc_rlim_nofile(me);
            if (newfd < 0 || (uint32_t)newfd >= rlim) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            if (oldfd == newfd) {
                regs->eax = (regs->eax == SYS_DUP3) ? (uint32_t) -EINVAL : (uint32_t) newfd;
                break;
            }
            if (me->fds[newfd]) {
                open_file_t* old_of = me->fds[newfd];
                me->fds[newfd] = 0;
                me->fd_flags[newfd] = 0;
                vfs_close(old_of);
            }
            me->fds[newfd] = me->fds[oldfd];
            me->fd_flags[newfd] = (dflags & O_CLOEXEC) ? FD_CLOEXEC : 0;
            open_file_ref(me->fds[newfd]);
            regs->eax = (uint32_t) newfd;
            break;
        }

        case SYS_FCNTL: {
            int fd = (int) regs->ebx;
            int cmd = (int) regs->ecx;
            int arg = (int) regs->edx;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            if (cmd == F_GETFD) {
                regs->eax = (uint32_t) me->fd_flags[fd];
            } else if (cmd == F_SETFD) {
                me->fd_flags[fd] = (uint8_t) (arg & FD_CLOEXEC);
                regs->eax = 0;
            } else if (cmd == F_GETFL) {
                regs->eax = (uint32_t) me->fds[fd]->flags;
            } else if (cmd == F_SETFL) {
                int allowed = O_APPEND | O_NONBLOCK | O_NONBLOCK_LINUX;
                me->fds[fd]->flags = (me->fds[fd]->flags & ~allowed) | (arg & allowed);
                if (me->fds[fd]->type == OPEN_FILE_SOCKET && me->fds[fd]->sock) {
                    socket_t* so = (socket_t*)me->fds[fd]->sock;
                    if (arg & (O_NONBLOCK | O_NONBLOCK_LINUX)) {
                        so->flags |= SOCK_NONBLOCK;
                    } else {
                        so->flags &= ~(SOCK_NONBLOCK | O_NONBLOCK_LINUX);
                    }
                }
                regs->eax = 0;
            } else if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
                if (arg < 0 || (uint32_t)arg >= proc_rlim_nofile(me)) {
                    regs->eax = (uint32_t) -EINVAL;
                    break;
                }
                int new_fd = alloc_fd_slot_from(me, arg);
                if (new_fd < 0) {
                    regs->eax = (uint32_t) new_fd;
                } else {
                    me->fds[new_fd] = me->fds[fd];
                    me->fd_flags[new_fd] = (cmd == F_DUPFD_CLOEXEC) ? FD_CLOEXEC : 0;
                    open_file_ref(me->fds[new_fd]);
                    regs->eax = (uint32_t) new_fd;
                }
            } else if (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW ||
                       cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW) {
                void* ufl = (void*) regs->edx;
                if (validate_user_buffer(ufl, sizeof(struct linux_flock), 1) != 0) {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
                struct linux_flock kfl;
                if (copy_from_user(&kfl, ufl, sizeof(kfl)) != 0) {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
                int r = fcntl_flock_op(me->fds[fd], cmd, &kfl);
                if (r == 0 && (cmd == F_GETLK || cmd == F_OFD_GETLK)) {
                    if (copy_to_user(ufl, &kfl, sizeof(kfl)) != 0) {
                        regs->eax = (uint32_t) -EFAULT;
                        break;
                    }
                }
                regs->eax = (uint32_t) r;
            } else {
                regs->eax = (uint32_t) -EINVAL;
            }
            break;
        }

        case __NR_madvise: {
            regs->eax = 0;
            break;
        }

        case __NR_mlock:
        case __NR_munlock: {
            uint64_t addr = regs->ebx;
            uint64_t len = regs->ecx;
            if (addr >= 0x0000800000000000ULL || (len > 0 && addr + len < addr) || addr + len > 0x0000800000000000ULL) {
                regs->eax = (uint64_t) -ENOMEM;
            } else {
                regs->eax = 0;
            }
            break;
        }

        case __NR_mlockall:
        case __NR_munlockall: {
            regs->eax = 0;
            break;
        }

        case __NR_fadvise64: {
            int fd = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (!me || fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint64_t) -EBADF;
            } else {
                regs->eax = 0;
            }
            break;
        }

        case __NR_arch_prctl: {
            int code = (int) regs->ebx;
            uint64_t addr = regs->ecx;
            process_t* me = scheduler_current();
            if (!me) { regs->eax = (uint64_t) -ESRCH; break; }
            if (code == 0x1002) { /* ARCH_SET_FS */
                if (addr >= 0x0000800000000000ULL) {
                    regs->eax = (uint64_t) -EPERM;
                    break;
                }
                me->fs_base = addr;
                wrmsr64(MSR_FS_BASE, addr);
                regs->eax = 0;
            } else if (code == 0x1003) { /* ARCH_GET_FS */
                uint64_t* uptr = (uint64_t*) addr;
                int err = validate_user_buffer(uptr, sizeof(uint64_t), 1);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                copy_to_user(uptr, &me->fs_base, sizeof(uint64_t));
                regs->eax = 0;
            } else if (code == 0x1001) { /* ARCH_SET_GS */
                if (addr >= 0x0000800000000000ULL) {
                    regs->eax = (uint64_t) -EPERM;
                    break;
                }
                me->gs_base = addr;
                regs->eax = 0;
            } else if (code == 0x1004) { /* ARCH_GET_GS */
                uint64_t* uptr = (uint64_t*) addr;
                int err = validate_user_buffer(uptr, sizeof(uint64_t), 1);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                copy_to_user(uptr, &me->gs_base, sizeof(uint64_t));
                regs->eax = 0;
            } else {
                regs->eax = (uint64_t) -EINVAL;
            }
            break;
        }

        case __NR_prctl: {
            int option = (int) regs->ebx;
            uint64_t arg2 = regs->ecx;
            process_t* me = scheduler_current();
            if (option == 15 && me) { /* PR_SET_NAME */
                const char* uname = (const char*) arg2;
                if (validate_user_string(uname) == 0) {
                    int i = 0;
                    while (uname[i] && i < 15) {
                        me->name[i] = uname[i];
                        i++;
                    }
                    me->name[i] = '\0';
                }
                regs->eax = 0;
            } else if (option == 16 && me) { /* PR_GET_NAME */
                char* uname = (char*) arg2;
                if (validate_user_buffer(uname, 16, 1) == 0) {
                    char buf[16];
                    memset(buf, 0, 16);
                    for (int i = 0; i < 15 && me->name[i]; i++) buf[i] = me->name[i];
                    copy_to_user(uname, buf, 16);
                    regs->eax = 0;
                } else {
                    regs->eax = (uint64_t) -EFAULT;
                }
            } else if (option == 38) { /* PR_SET_NO_NEW_PRIVS */
                regs->eax = 0;
            } else {
                regs->eax = (uint64_t) -EINVAL;
            }
            break;
        }

        case __NR_set_tid_address: {
            int* tidptr = (int*) regs->ebx;
            process_t* me = scheduler_current();
            if (me) {
                if (tidptr && validate_user_buffer(tidptr, sizeof(int), 1) != 0) {
                    regs->eax = (uint64_t) -EFAULT;
                    break;
                }
                me->clear_child_tid = tidptr;
                regs->eax = (uint64_t) me->tid;
            } else {
                regs->eax = 0;
            }
            break;
        }

        case __NR_set_robust_list: {
            void* head = (void*) regs->ebx;
            size_t len = (size_t) regs->ecx;
            if (len != 24 /* sizeof(struct robust_list_head) */) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }
            process_t* me = scheduler_current();
            if (me) {
                me->robust_list_head = head;
                regs->eax = 0;
            } else {
                regs->eax = (uint64_t) -ESRCH;
            }
            break;
        }

        case __NR_get_robust_list: {
            int pid = (int) regs->ebx;
            void** head_ptr = (void**) regs->ecx;
            size_t* len_ptr = (size_t*) regs->edx;
            process_t* me = scheduler_current();
            process_t* target = (pid == 0) ? me : process_find_by_tid(pid);
            if (!target) { regs->eax = (uint64_t) -ESRCH; break; }
#ifndef MYOS_MUTATE_GET_ROBUST_LIST
            if (me && me->agent_id > 0 && target->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "get_robust_list outside sandbox");
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
#endif
            if (validate_user_buffer(head_ptr, sizeof(void*), 1) != 0 ||
                validate_user_buffer(len_ptr, sizeof(size_t), 1) != 0) {
                regs->eax = (uint64_t) -EFAULT;
                break;
            }
            size_t len = 24;
            copy_to_user(head_ptr, &target->robust_list_head, sizeof(void*));
            copy_to_user(len_ptr, &len, sizeof(size_t));
            regs->eax = 0;
            break;
        }

        case __NR_futex: {
            regs->eax = (uint64_t) sys_futex((uint32_t*) regs->ebx, (int) regs->ecx, (uint32_t) regs->edx,
                                             (const struct timespec*) regs->esi, (uint32_t*) regs->edi, (uint32_t) regs->ebp);
            break;
        }

        case __NR_sched_getaffinity: {
            int pid = (int) regs->ebx;
            size_t cpusetsize = (size_t) regs->ecx;
            unsigned long* mask = (unsigned long*) regs->edx;
            process_t* me = scheduler_current();
            if (pid != 0 && (!me || pid != me->pid)) {
                process_t* target = process_find_by_pid(pid);
                if (!target) { regs->eax = (uint64_t) -ESRCH; break; }
#ifndef MYOS_MUTATE_SCHED_AFFINITY
                if (me && me->agent_id > 0 && target->agent_id != me->agent_id) {
                    agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "sched_getaffinity outside sandbox");
                    regs->eax = (uint64_t) -ESRCH;
                    break;
                }
#endif
            }
            if (cpusetsize < sizeof(unsigned long)) { regs->eax = (uint64_t) -EINVAL; break; }
            if (validate_user_buffer(mask, sizeof(unsigned long), 1) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
            unsigned long cpu_mask = 1;
            copy_to_user(mask, &cpu_mask, sizeof(unsigned long));
            regs->eax = sizeof(unsigned long);
            break;
        }

        case __NR_sched_setaffinity: {
            int pid = (int) regs->ebx;
            size_t cpusetsize = (size_t) regs->ecx;
            unsigned long* mask = (unsigned long*) regs->edx;
            process_t* me = scheduler_current();
            if (pid != 0 && (!me || pid != me->pid)) {
                process_t* target = process_find_by_pid(pid);
                if (!target) { regs->eax = (uint64_t) -ESRCH; break; }
#ifndef MYOS_MUTATE_SCHED_AFFINITY
                if (me && me->agent_id > 0 && target->agent_id != me->agent_id) {
                    agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "sched_setaffinity outside sandbox");
                    regs->eax = (uint64_t) -ESRCH;
                    break;
                }
#endif
            }
            if (cpusetsize < sizeof(unsigned long)) { regs->eax = (uint64_t) -EINVAL; break; }
            if (validate_user_buffer(mask, sizeof(unsigned long), 0) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
            unsigned long cpu_mask = 0;
            copy_from_user(&cpu_mask, mask, sizeof(unsigned long));
            if (!(cpu_mask & 1)) { regs->eax = (uint64_t) -EINVAL; break; }
            regs->eax = 0;
            break;
        }

        case __NR_getcpu: {
            unsigned* cpu = (unsigned*) regs->ebx;
            unsigned* node = (unsigned*) regs->ecx;
            unsigned zero = 0;
            if (cpu && validate_user_buffer(cpu, sizeof(unsigned), 1) == 0) copy_to_user(cpu, &zero, sizeof(unsigned));
            if (node && validate_user_buffer(node, sizeof(unsigned), 1) == 0) copy_to_user(node, &zero, sizeof(unsigned));
            regs->eax = 0;
            break;
        }

        case __NR_rseq:
        case __NR_membarrier: {
            regs->eax = (uint64_t) -ENOSYS;
            break;
        }

        case __NR_rt_sigqueueinfo: {
            int pid = (int) regs->ebx;
            int sig = (int) regs->ecx;
            if (sig < 0 || sig >= NSIG) { regs->eax = (uint64_t) -EINVAL; break; }
            process_t* me = scheduler_current();
            process_t* target = process_find_by_pid(pid);
            if (!target || target->state == PROC_UNUSED || target->state == PROC_ZOMBIE) {
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
#ifndef MYOS_MUTATE_RT_SIGQUEUEINFO
            if (me && me->agent_id > 0 && target->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "rt_sigqueueinfo outside sandbox");
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
#endif
            if (sig == 0) { regs->eax = 0; break; }
            regs->eax = (uint64_t) sig_send(target, sig);
            break;
        }

        case __NR_rt_sigtimedwait: {
            const void* uthese = (const void*) regs->ebx;
            size_t sigsetsize = (size_t) regs->esi;
            if (sigsetsize < sizeof(sigset_t)) { regs->eax = (uint64_t) -EINVAL; break; }
            if (validate_user_buffer(uthese, sizeof(sigset_t), 0) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
            sigset_t these = 0;
            copy_from_user(&these, uthese, sizeof(sigset_t));
            process_t* me = scheduler_current();
            if (!me) { regs->eax = (uint64_t) -ESRCH; break; }
            sigset_t match = me->sig_pending & these;
            if (me->group) match |= (me->group->sig_pending_group & these);
            if (match) {
                for (int s = 1; s < NSIG; s++) {
                    if (match & sigmask(s)) {
                        me->sig_pending &= ~sigmask(s);
                        if (me->group) me->group->sig_pending_group &= ~sigmask(s);
                        regs->eax = (uint64_t) s;
                        break;
                    }
                }
            } else {
                regs->eax = (uint64_t) -EAGAIN;
            }
            break;
        }

        case SYS_GETUID:
        case SYS_GETGID:
        case SYS_GETEUID:
        case SYS_GETEGID: {
            process_t* me = scheduler_current();
            regs->eax = (me && me->agent_id > 0) ? (uint64_t)(1000 + me->agent_id) : 0;
            break;
        }

        case SYS_SETUID:
        case SYS_SETGID:
        case __NR_setreuid:
        case __NR_setregid:
        case __NR_setresuid:
        case __NR_setresgid:
        case __NR_setgroups: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                regs->eax = (uint64_t) -EPERM;
            } else {
                regs->eax = 0;
            }
            break;
        }

        case __NR_getresuid:
        case __NR_getresgid: {
            uint32_t* r = (uint32_t*) regs->ebx;
            uint32_t* e = (uint32_t*) regs->ecx;
            uint32_t* s = (uint32_t*) regs->edx;
            process_t* me = scheduler_current();
            uint32_t id = (me && me->agent_id > 0) ? (uint32_t)(1000 + me->agent_id) : 0;
            if (r) {
                if (validate_user_buffer(r, sizeof(uint32_t), 1) != 0) { regs->eax = (uint64_t)-EFAULT; break; }
                copy_to_user(r, &id, sizeof(uint32_t));
            }
            if (e) {
                if (validate_user_buffer(e, sizeof(uint32_t), 1) != 0) { regs->eax = (uint64_t)-EFAULT; break; }
                copy_to_user(e, &id, sizeof(uint32_t));
            }
            if (s) {
                if (validate_user_buffer(s, sizeof(uint32_t), 1) != 0) { regs->eax = (uint64_t)-EFAULT; break; }
                copy_to_user(s, &id, sizeof(uint32_t));
            }
            regs->eax = 0;
            break;
        }

        case __NR_getgroups: {
            int size = (int) regs->ebx;
            uint32_t* list = (uint32_t*) regs->ecx;
            if (size < 0) { regs->eax = (uint64_t) -EINVAL; break; }
            if (size == 0) { regs->eax = 1; break; }
            if (validate_user_buffer(list, sizeof(uint32_t), 1) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
            process_t* me = scheduler_current();
            uint32_t gid = (me && me->agent_id > 0) ? (uint32_t)(1000 + me->agent_id) : 0;
            copy_to_user(list, &gid, sizeof(uint32_t));
            regs->eax = 1;
            break;
        }

        case __NR_getpgrp: {
            process_t* me = scheduler_current();
            regs->eax = (uint64_t)(me ? me->pgid : 0);
            break;
        }

        case __NR_tkill: {
            int tid = (int) regs->ebx;
            int sig = (int) regs->ecx;
            if (sig < 0 || sig >= NSIG) { regs->eax = (uint64_t) -EINVAL; break; }
            process_t* p = process_find_by_tid(tid);
            if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) {
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0 && p->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "tkill outside sandbox denied");
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
            if (sig == 0) { regs->eax = 0; break; }
            regs->eax = (uint64_t) sig_send(p, sig);
            break;
        }

        case __NR_tgkill: {
            int tgid = (int) regs->ebx;
            int tid  = (int) regs->ecx;
            int sig  = (int) regs->edx;
            if (sig < 0 || sig >= NSIG) { regs->eax = (uint64_t) -EINVAL; break; }
            process_t* p = process_find_by_tid(tid);
            if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE || (tgid > 0 && p->pid != tgid)) {
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0 && p->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "tgkill outside sandbox denied");
                regs->eax = (uint64_t) -ESRCH;
                break;
            }
            if (sig == 0) { regs->eax = 0; break; }
            regs->eax = (uint64_t) sig_send(p, sig);
            break;
        }

        case __NR_sched_yield: {
            scheduler_yield();
            regs->eax = 0;
            break;
        }

        case SYS_UNAME: {
            void* ubuf = (void*) regs->ebx;
            struct linux_utsname {
                char sysname[65];
                char nodename[65];
                char release[65];
                char version[65];
                char machine[65];
                char domainname[65];
            };
            int err = validate_user_buffer(ubuf, sizeof(struct linux_utsname), 1);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            struct linux_utsname kuts;
            memset(&kuts, 0, sizeof(kuts));
            memcpy(kuts.sysname, "MyOS", 5);
            memcpy(kuts.nodename, "myos", 5);
            memcpy(kuts.release, "6.1.0-myos", 11);
            /* Honest single-core non-SMP kernel version with real compiler build timestamp */
            ksnprintf(kuts.version, sizeof(kuts.version), "#1 UP PREEMPT %s %s x86_64", __DATE__, __TIME__);
            memcpy(kuts.machine, "x86_64", 7);
            memcpy(kuts.domainname, "(none)", 7);
            copy_to_user(ubuf, &kuts, sizeof(kuts));
            regs->eax = 0;
            break;
        }

        case SYS_SYSINFO: {
            void* uinfo = (void*) regs->ebx;
            struct linux_sysinfo {
                int64_t  uptime;
                uint64_t loads[3];
                uint64_t totalram;
                uint64_t freeram;
                uint64_t sharedram;
                uint64_t bufferram;
                uint64_t totalswap;
                uint64_t freeswap;
                uint16_t procs;
                uint16_t pad;
                uint32_t pad2;
                uint64_t totalhigh;
                uint64_t freehigh;
                uint32_t mem_unit;
            };
            _Static_assert(sizeof(struct linux_sysinfo) == 112, "as in Linux: a larger copy overwrites the caller's stack");
            int err = validate_user_buffer(uinfo, sizeof(struct linux_sysinfo), 1);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            struct linux_sysinfo ksi;
            memset(&ksi, 0, sizeof(ksi));
            ksi.uptime = timer_get_ticks() / 100u;
            ksi.totalram = (uint64_t) pmm_total_count() * 4096ULL;
            ksi.freeram = (uint64_t) pmm_free_frame_count() * 4096ULL;
            uint16_t nprocs = 0;
            for (int i = 0; i < MAX_PROCESSES; i++) {
                process_t* p = process_table_entry(i);
                if (p && p->state != PROC_UNUSED) nprocs++;
            }
            ksi.procs = nprocs;
            ksi.mem_unit = 1;
            copy_to_user(uinfo, &ksi, sizeof(ksi));
            regs->eax = 0;
            break;
        }

        case SYS_GETRLIMIT:
        case __NR_setrlimit:
        case SYS_PRLIMIT64: {
            struct linux_rlimit64 {
                uint64_t rlim_cur;
                uint64_t rlim_max;
            };
            int resource;
            const struct linux_rlimit64* new_rlim = NULL;
            struct linux_rlimit64* old_rlim = NULL;
            process_t* me = scheduler_current();
            if (regs->eax == SYS_PRLIMIT64) {
                int pid = (int) regs->ebx;
                if (pid != 0 && me && pid != me->pid) {
                    regs->eax = (uint64_t) -EPERM;
                    break;
                }
                resource = (int) regs->ecx;
                new_rlim = (const struct linux_rlimit64*) regs->edx;
                old_rlim = (struct linux_rlimit64*) regs->esi;
            } else if (regs->eax == SYS_GETRLIMIT) {
                resource = (int) regs->ebx;
                old_rlim = (struct linux_rlimit64*) regs->ecx;
            } else {
                resource = (int) regs->ebx;
                new_rlim = (const struct linux_rlimit64*) regs->ecx;
            }
            struct linux_rlimit64 kn;
            if (new_rlim) {
                int err = validate_user_buffer(new_rlim, sizeof(struct linux_rlimit64), 0);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                copy_from_user(&kn, new_rlim, sizeof(kn));
                if (kn.rlim_cur > kn.rlim_max) {
                    regs->eax = (uint64_t) -EINVAL;
                    break;
                }
            }
            if (old_rlim) {
                int err = validate_user_buffer(old_rlim, sizeof(struct linux_rlimit64), 1);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                struct linux_rlimit64 kr;
                if (resource == 3) { /* RLIMIT_STACK */
                    kr.rlim_cur = USER_STACK_MAX_GROWTH;
                    kr.rlim_max = USER_STACK_MAX_GROWTH;
                } else if (resource == 7) { /* RLIMIT_NOFILE */
                    kr.rlim_cur = (me && me->group && me->group->rlim_nofile_cur) ? me->group->rlim_nofile_cur : MAX_FDS;
                    kr.rlim_max = (me && me->group && me->group->rlim_nofile_max) ? me->group->rlim_nofile_max : MAX_FDS;
                } else {
                    kr.rlim_cur = ~0ULL;
                    kr.rlim_max = ~0ULL;
                }
                copy_to_user(old_rlim, &kr, sizeof(kr));
            }
            if (new_rlim && resource == 7 && me && me->group) {
                uint64_t cur_max = me->group->rlim_nofile_max ? me->group->rlim_nofile_max : MAX_FDS;
                if (kn.rlim_max > cur_max || kn.rlim_max > MAX_FDS) {
                    if (me->agent_id > 0 || kn.rlim_max > MAX_FDS) {
                        regs->eax = (uint64_t) -EPERM;
                        break;
                    }
                }
                me->group->rlim_nofile_cur = (uint32_t) kn.rlim_cur;
                me->group->rlim_nofile_max = (uint32_t) kn.rlim_max;
            }
            regs->eax = 0;
            break;
        }

        case __NR_getrusage: {
            void* usage = (void*) regs->ecx;
            int err = validate_user_buffer(usage, 144, 1);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            uint8_t kusage[144];
            memset(kusage, 0, sizeof(kusage));
            copy_to_user(usage, kusage, sizeof(kusage));
            regs->eax = 0;
            break;
        }

        case SYS_GETRANDOM: {
            void* ubuf = (void*) regs->ebx;
            uint64_t buflen = regs->ecx;
            if (buflen == 0) { regs->eax = 0; break; }
            if (buflen > 0x7FFFF000ULL) buflen = 0x7FFFF000ULL;
            int err = validate_user_buffer(ubuf, buflen, 1);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            uint8_t tmp[256];
            uint64_t done = 0;
            while (done < buflen) {
                uint32_t chunk = (uint32_t)((buflen - done > sizeof(tmp)) ? sizeof(tmp) : (buflen - done));
                random_get_bytes(tmp, chunk);
                copy_to_user((uint8_t*)ubuf + done, tmp, chunk);
                done += chunk;
            }
            regs->eax = buflen;
            break;
        }

        case __NR_statfs:
        case __NR_fstatfs: {
            void* ubuf = (void*) regs->ecx;
            process_t* me = scheduler_current();
            uint64_t space[3] = { 0, 0, 0 };
            if (regs->eax == __NR_statfs) {
                const char* upath = (const char*) regs->ebx;
                int err = validate_user_string(upath);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                char full_path[PATH_MAX];
                vfs_path_canonical(upath, me->cwd, full_path, sizeof(full_path));
#ifndef MYOS_MUTATE_STATFS
                if (me->agent_id > 0) {
                    int aerr = agent_check_access(me, CAP_FS_READ, full_path, "statfs");
                    if (aerr < 0) { regs->eax = (uint64_t) aerr; break; }
                }
#endif
                vnode_t* vn = 0;
                char resolved_canon[PATH_MAX];
                resolved_canon[0] = '\0';
                int ret = vfs_resolve_path_ex(upath, me->cwd, &vn, 1, resolved_canon, sizeof(resolved_canon));
                if (ret != 0 || !vn) {
                    regs->eax = (uint64_t) (ret ? ret : -ENOENT);
                    break;
                }
                if (vn->ops && vn->ops->statfs) vn->ops->statfs(vn, space);
                vnode_unref(vn);
#ifndef MYOS_MUTATE_STATFS
                if (me->agent_id > 0 && resolved_canon[0]) {
                    int aerr = agent_check_access(me, CAP_FS_READ, resolved_canon, "statfs");
                    if (aerr < 0) { regs->eax = (uint64_t) aerr; break; }
                }
#endif
            } else {
                int fd = (int) regs->ebx;
                if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                    regs->eax = (uint64_t) -EBADF;
                    break;
                }
                vnode_t* vn = me->fds[fd]->type == OPEN_FILE_VNODE ? me->fds[fd]->vnode : 0;
                if (vn && vn->ops && vn->ops->statfs) vn->ops->statfs(vn, space);
            }
            int err = validate_user_buffer(ubuf, 120, 1);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            uint64_t kstatfs[15];
            memset(kstatfs, 0, sizeof(kstatfs));
            kstatfs[0] = 0x4d44; /* MSDOS_SUPER_MAGIC / TMPFS_MAGIC */
            kstatfs[1] = 4096;   /* f_bsize */
            kstatfs[2] = 16384;  /* f_blocks */
            kstatfs[3] = 8192;   /* f_bfree */
            kstatfs[4] = 8192;   /* f_bavail */
            if (space[0]) { /* the file system knows; the others get made-up numbers */
                kstatfs[0] = 0x4653794D; /* "MyFS" */
                for (int i = 0; i < 3; i++) kstatfs[2 + i] = space[i];
            }
            kstatfs[5] = 4096;   /* f_files */
            kstatfs[6] = 2048;   /* f_ffree */
            kstatfs[8] = 255;    /* f_namelen */
            kstatfs[9] = 4096;   /* f_frsize */
            copy_to_user(ubuf, kstatfs, sizeof(kstatfs));
            regs->eax = 0;
            break;
        }

        case __NR_clock_getres: {
            struct timespec* res = (struct timespec*) regs->ecx;
            if (res) {
                int err = validate_user_buffer(res, sizeof(struct timespec), 1);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                struct timespec kres = { 0, clock_is_exact() ? 1L : (long)NS_PER_TICK };
                copy_to_user(res, &kres, sizeof(kres));
            }
            regs->eax = 0;
            break;
        }

        case __NR_clock_nanosleep: {
            int flags = (int) regs->ecx;
            const struct timespec* req = (const struct timespec*) regs->edx;
            struct timespec* rem = (struct timespec*) regs->esi;
            int err = validate_user_buffer(req, sizeof(struct timespec), 0);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            struct timespec kreq;
            copy_from_user(&kreq, req, sizeof(struct timespec));
            if (kreq.tv_nsec < 0 || kreq.tv_nsec >= 1000000000L) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }
            const int clk = (int) regs->ebx;
            uint64_t until;
            if (kreq.tv_sec < 0) { regs->eax = (uint64_t) -EINVAL; break; }
            if (flags & 1) { /* TIMER_ABSTIME */
                uint64_t sec = (uint64_t) kreq.tv_sec;
                if (clk == CLOCK_REALTIME) sec = sec > clock_real_sec() ? sec - clock_real_sec() : 0;
                until = sec > CLOCK_NEVER / NS_PER_SEC - 2 ? CLOCK_NEVER : sec * NS_PER_SEC + (uint64_t) kreq.tv_nsec;
            } else {
                until = clock_deadline((uint64_t) kreq.tv_sec, (uint64_t) kreq.tv_nsec);
            }
            regs->eax = (uint64_t) finish_sleep(until, flags & 1 ? NULL : rem);
            break;
        }

        case __NR_rt_sigpending: {
            sigset_t* uset = (sigset_t*) regs->ebx;
            int err = validate_user_buffer(uset, sizeof(sigset_t), 1);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            process_t* me = scheduler_current();
            sigset_t pend = me ? (me->sig_pending & me->sig_blocked) : 0;
            copy_to_user(uset, &pend, sizeof(sigset_t));
            regs->eax = 0;
            break;
        }

        case __NR_rt_sigsuspend: {
            const sigset_t* umask = (const sigset_t*) regs->ebx;
            int err = validate_user_buffer(umask, sizeof(sigset_t), 0);
            if (err != 0) { regs->eax = (uint64_t) err; break; }
            process_t* me = scheduler_current();
            sigset_t old_mask = me->sig_blocked;
            sigset_t new_mask = 0;
            copy_from_user(&new_mask, umask, sizeof(sigset_t));
            new_mask &= ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
            me->sig_blocked = new_mask;
            int r = sys_pause();
            me->sig_blocked = old_mask;
            regs->eax = (uint64_t) r;
            break;
        }

        case __NR_sigaltstack: {
            const stack_t* uss = (const stack_t*) regs->ebx;
            stack_t* uoss = (stack_t*) regs->ecx;
            process_t* me = scheduler_current();
            if (!me) { regs->eax = (uint64_t) -ESRCH; break; }
            if (uoss) {
                int err = validate_user_buffer(uoss, sizeof(stack_t), 1);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                copy_to_user(uoss, &me->sigaltstack, sizeof(stack_t));
            }
            if (uss) {
                int err = validate_user_buffer(uss, sizeof(stack_t), 0);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                stack_t new_ss;
                copy_from_user(&new_ss, uss, sizeof(stack_t));
                if (new_ss.ss_flags & ~(SS_ONSTACK | SS_DISABLE)) {
                    regs->eax = (uint64_t) -EINVAL;
                    break;
                }
                if (!(new_ss.ss_flags & SS_DISABLE) && new_ss.ss_size < 2048) {
                    regs->eax = (uint64_t) -ENOMEM;
                    break;
                }
                me->sigaltstack = new_ss;
            }
            regs->eax = 0;
            break;
        }

        case __NR_ppoll: {
            const struct timespec* uts = (const struct timespec*) regs->edx;
            const sigset_t* usigmask = (const sigset_t*) regs->esi;
            size_t sigsetsize = (size_t) regs->edi;
            int timeout = -1;
            if (uts) {
                int err = validate_user_buffer(uts, sizeof(struct timespec), 0);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                struct timespec kts;
                copy_from_user(&kts, uts, sizeof(kts));
                if (kts.tv_sec < 0 || kts.tv_nsec < 0 || kts.tv_nsec >= 1000000000L) {
                    regs->eax = (uint64_t) -EINVAL;
                    break;
                }
                timeout = (int)(kts.tv_sec * 1000LL + (kts.tv_nsec + 999999LL) / 1000000LL);
            }
            if (usigmask) {
                if (sigsetsize != sizeof(sigset_t)) { regs->eax = (uint64_t) -EINVAL; break; }
                int err = validate_user_buffer(usigmask, sizeof(sigset_t), 0);
                if (err != 0) { regs->eax = (uint64_t) err; break; }
                sigset_t kset = 0;
                copy_from_user(&kset, usigmask, sizeof(sigset_t));
                process_t* me = scheduler_current();
                if (me) {
                    me->saved_sigmask = me->sig_blocked;
                    me->has_saved_sigmask = 1;
                    me->sig_blocked = kset & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
                }
            }
            regs->edx = (uint64_t)(int64_t)timeout;
            goto do_poll_common;
        }

        case __NR_select:
        case __NR_pselect6: {
            int nfds = (int) regs->ebx;
            uint64_t* readfds = (uint64_t*) regs->ecx;
            uint64_t* writefds = (uint64_t*) regs->edx;
            uint64_t* exceptfds = (uint64_t*) regs->esi;
            void* utimeout = (void*) regs->edi;
            if (nfds < 0 || nfds > 1024) { regs->eax = (uint64_t) -EINVAL; break; }
            if (nfds > MAX_FDS) nfds = MAX_FDS;
            int timeout_ms = -1; /* 0: do not wait, less: for ever */
            uint64_t wait_ns = 0;
            if (utimeout) {
                if (regs->eax == __NR_select) {
                    struct timeval ktv;
                    if (validate_user_buffer(utimeout, sizeof(ktv), 0) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                    copy_from_user(&ktv, utimeout, sizeof(ktv));
                    if (ktv.tv_sec < 0 || ktv.tv_usec < 0) { regs->eax = (uint64_t) -EINVAL; break; }
                    wait_ns = (uint64_t)ktv.tv_sec > CLOCK_NEVER / NS_PER_SEC - 2 ? CLOCK_NEVER
                                  : (uint64_t)ktv.tv_sec * NS_PER_SEC + (uint64_t)ktv.tv_usec * 1000U;
                } else {
                    struct timespec kts;
                    if (validate_user_buffer(utimeout, sizeof(kts), 0) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                    copy_from_user(&kts, utimeout, sizeof(kts));
                    if (kts.tv_sec < 0 || kts.tv_nsec < 0 || kts.tv_nsec >= 1000000000L) {
                        regs->eax = (uint64_t) -EINVAL;
                        break;
                    }
                    wait_ns = (uint64_t)kts.tv_sec > CLOCK_NEVER / NS_PER_SEC - 2 ? CLOCK_NEVER
                                  : (uint64_t)kts.tv_sec * NS_PER_SEC + (uint64_t)kts.tv_nsec;
                }
                timeout_ms = wait_ns != 0;
            }
            if (regs->eax == __NR_pselect6 && regs->ebp) {
                struct pselect_sigarg { const sigset_t* ss; size_t ss_len; } psa;
                if (validate_user_buffer((void*)regs->ebp, sizeof(psa), 0) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                copy_from_user(&psa, (void*)regs->ebp, sizeof(psa));
                if (psa.ss) {
                    if (psa.ss_len != sizeof(sigset_t)) { regs->eax = (uint64_t) -EINVAL; break; }
                    if (validate_user_buffer(psa.ss, sizeof(sigset_t), 0) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                    sigset_t kset = 0;
                    copy_from_user(&kset, psa.ss, sizeof(sigset_t));
                    process_t* me_ps = scheduler_current();
                    if (me_ps) {
                        me_ps->saved_sigmask = me_ps->sig_blocked;
                        me_ps->has_saved_sigmask = 1;
                        me_ps->sig_blocked = kset & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
                    }
                }
            }
            size_t mask_bytes = (nfds > 64) ? (2 * sizeof(uint64_t)) : sizeof(uint64_t);
            uint64_t rmask[2] = {0, 0}, wmask[2] = {0, 0}, emask[2] = {0, 0};
            if (readfds) {
                if (validate_user_buffer(readfds, mask_bytes, 1) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                copy_from_user(rmask, readfds, mask_bytes);
            }
            if (writefds) {
                if (validate_user_buffer(writefds, mask_bytes, 1) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                copy_from_user(wmask, writefds, mask_bytes);
            }
            if (exceptfds) {
                if (validate_user_buffer(exceptfds, mask_bytes, 1) != 0) { regs->eax = (uint64_t) -EFAULT; break; }
                copy_from_user(emask, exceptfds, mask_bytes);
            }
            process_t* me = scheduler_current();
            const uint64_t deadline = timeout_ms > 0 ? clock_deadline(0, wait_ns) : 0;
            uint64_t out_r[2] = {0, 0}, out_w[2] = {0, 0}, out_e[2] = {0, 0};
            int total_ready = 0;
            for (;;) {
                if (signal_has_deliverable(me)) {
                    total_ready = -EINTR;
                    break;
                }
                uint64_t wake_seq = scheduler_wake_epoch();
                me->num_poll_channels = 0;
                out_r[0] = out_r[1] = 0; out_w[0] = out_w[1] = 0; out_e[0] = out_e[1] = 0;
                total_ready = 0;
                for (int fd = 0; fd < nfds; fd++) {
                    int w = fd >> 6;
                    uint64_t b = 1ULL << (fd & 63);
                    short ev = 0;
                    if (rmask[w] & b) ev |= POLLIN;
                    if (wmask[w] & b) ev |= POLLOUT;
                    if (emask[w] & b) ev |= POLLERR;
                    if (!ev) continue;
                    if (!me->fds[fd]) {
                        total_ready = -EBADF;
                        break;
                    }
                    void* chan = NULL;
                    short rev = vfs_poll(me->fds[fd], ev, &chan);
                    if ((rmask[w] & b) && (rev & (POLLIN | POLLHUP | POLLERR))) {
                        out_r[w] |= b;
                        total_ready++;
                    }
                    if ((wmask[w] & b) && (rev & (POLLOUT | POLLERR))) {
                        out_w[w] |= b;
                        total_ready++;
                    }
                    if ((emask[w] & b) && (rev & POLLERR)) {
                        out_e[w] |= b;
                        total_ready++;
                    }
                    if (rev == 0 && chan && me->num_poll_channels < MAX_POLL_CHANNELS) {
                        me->poll_channels[me->num_poll_channels++] = chan;
                    }
                }
                if (total_ready != 0 || timeout_ms == 0) break;
                if (timeout_ms > 0 && clock_ns() >= deadline) break;
                MIGHT_SLEEP("sys_select");
                STRESS_PREEMPT("select_before_sleep", 8);
                uint64_t sf = irq_save();
                if (scheduler_wake_epoch() != wake_seq || signal_has_deliverable(me)) {
                    irq_restore(sf);
                    continue;
                }
                if (timeout_ms > 0) {
                    if (clock_ns() >= deadline) { irq_restore(sf); break; }
                    timer_sleep_until(me, deadline);
                    if (me->num_poll_channels < MAX_POLL_CHANNELS)
                        me->poll_channels[me->num_poll_channels++] = &me->sleep_deadline;
                }
                scheduler_sleep_poll_irq(sf);
                if (timeout_ms > 0) timer_sleep_dequeue(me);
            }
            me->num_poll_channels = 0;
            if (total_ready >= 0) {
                if (readfds) copy_to_user(readfds, out_r, mask_bytes);
                if (writefds) copy_to_user(writefds, out_w, mask_bytes);
                if (exceptfds) copy_to_user(exceptfds, out_e, mask_bytes);
            }
            regs->eax = (uint64_t) total_ready;
            break;
        }

        case SYS_TICKS: {
            regs->eax = timer_get_ticks();
            break;
        }

        case SYS_FREE_FRAMES: {
            regs->eax = pmm_free_frame_count();
            break;
        }

        case SYS_MMAP: {
            uint64_t addr_hint = regs->ebx;
            uint64_t len       = regs->ecx;
            int prot           = (int) regs->edx;
            int flags          = (int) regs->esi;
            int fd             = (int) regs->edi;
            uint64_t offset    = regs->ebp;
            process_t* me = scheduler_current();

            if (len == 0 || (offset & 0xFFFu)) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }

            /* Strict W^X policy: disallow simultaneous PROT_WRITE and PROT_EXEC */
            if ((prot & PROT_WRITE) && (prot & PROT_EXEC)) {
                if (me && me->agent_id > 0) {
                    agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "mmap: W^X violation (PROT_WRITE|PROT_EXEC)");
                }
                regs->eax = (uint64_t) -EACCES;
                break;
            }

            len = (len + 4095ULL) & ~4095ULL;

            if ((flags & MAP_ANON) && me && me->agent_id > 0) {
                uint64_t npages = len >> 12;
                if (npages > 0xFFFFFFFFULL || !agent_check_mem(me->agent_id, (uint32_t)npages)) {
                    regs->eax = (uint64_t) -ENOMEM;
                    break;
                }
            }

            struct vnode* file = NULL;
            const char* file_path = NULL;
            uint64_t file_size = 0;
            int is_device = 0;

            int is_shared = (flags & MAP_SHARED) ? 1 : 0;
            int is_private = (flags & MAP_PRIVATE) ? 1 : 0;
            if ((is_shared && is_private) || (!is_shared && !is_private)) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }

            if (!(flags & MAP_ANON)) {
                if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                    regs->eax = (uint64_t) -EBADF;
                    break;
                }
                open_file_t* of = me->fds[fd];
                if (!of->vnode) {
                    regs->eax = (uint64_t) -EACCES;
                    break;
                }
                file = of->vnode;
                file_path = of->path;
                if (file->ops && file->ops->mmap) {
                    is_device = 1;
                } else if (of->type != OPEN_FILE_VNODE) {
                    regs->eax = (uint64_t) -EACCES;
                    break;
                }

                /* Sandbox check: PROT_EXEC file mmap inside an agent requires CAP_EXEC on canonical path
                   (also covers dlopen loading a .so and inherited-fd PROT_EXEC attempts) */
#ifndef MYOS_MUTATE_DLOPEN
                if ((prot & PROT_EXEC) && me && me->agent_id > 0) {
                    if (!of->path[0]) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "mmap_exec: untracked fd");
                        regs->eax = (uint64_t) -EACCES;
                        break;
                    }
                    int aerr = agent_check_access(me, CAP_EXEC, of->path, "mmap_exec");
                    if (aerr < 0) {
                        regs->eax = (uint64_t) aerr;
                        break;
                    }
                }
#endif

                if (is_shared && !is_device) {
                    if (!tmpfs_is_tmpfs_vnode(file) && !(file->ops && file->ops->map_shared)) {
                        /* Writable MAP_SHARED needs a file system with map_shared: MyFS, but not FAT (-ENODEV);
                           read-only MAP_SHARED is supported via demand paging (e.g. GGUF weights). */
                        if (prot & PROT_WRITE) {
                            regs->eax = (uint64_t) -ENODEV;
                            break;
                        }
                    } else if ((prot & PROT_WRITE) && (of->flags & O_ACCMODE) == O_RDONLY) {
                        regs->eax = (uint64_t) -EACCES;
                        break;
                    }
                }

                if (offset < file->size) {
                    uint64_t rem = file->size - offset;
                    file_size = (len < rem) ? len : rem;
                } else {
                    file_size = 0;
                }
            }

            uint64_t target_addr = 0;
            if (flags & MAP_FIXED) {
                if (!addr_hint || (addr_hint & 0xFFFu) != 0 ||
                    addr_hint < 0x1000 || addr_hint + len > 0x0000800000000000ULL ||
                    addr_hint + len < addr_hint) {
                    regs->eax = (uint64_t) -EINVAL;
                    break;
                }
                target_addr = addr_hint;
            } else if (addr_hint != 0 && (addr_hint & 0xFFFu) == 0 &&
                       addr_hint >= 0x1000 && addr_hint + len <= 0x00007FFFFFFFFFFFULL &&
                       !(flags & MAP_FIXED)) {
                const uint64_t of = irq_save();
                if (!vma_overlaps(me, addr_hint, addr_hint + len)) target_addr = addr_hint;
                irq_restore(of);
            } /* else 0: vma_add() finds a place */

            uint32_t vma_flags = (flags & MAP_ANON) ? VMA_FLAG_ANON : VMA_FLAG_FILE;
            if (is_device) {
                vma_flags |= VMA_FLAG_DEVICE;
            }
            if (is_shared) {
                vma_flags |= VMA_FLAG_SHARED;
                /* Nor later with mprotect */
                if (file && !is_device && (me->fds[fd]->flags & O_ACCMODE) != O_RDWR) vma_flags |= VMA_FLAG_NOWRITE;
            }
            uint32_t vma_prot = 0;
            if (prot & PROT_READ)  vma_prot |= VMA_PROT_READ;
            if (prot & PROT_WRITE) vma_prot |= VMA_PROT_WRITE;
            if (prot & PROT_EXEC)  vma_prot |= VMA_PROT_EXEC;

            vma_t* new_vma = vma_create(target_addr, target_addr + len,
                                        vma_prot, vma_flags, file, offset, file_size);
            if (!new_vma) {
                regs->eax = (uint64_t) -ENOMEM;
                break;
            }
            if (file_path && file_path[0]) {
                vma_set_file_path(new_vma, file_path);
            }

            /* Another thread can take the place at the same moment: then once more */
            vma_t shared_copy; /* for the driver: the area itself can be gone by then */
            int placed = -ENOMEM;
            for (int tries = 0; tries < 8 && placed != 0; tries++) {
                if (flags & MAP_FIXED) {
                    placed = vma_unmap_range(me, target_addr, len);
                    if (placed != 0) break;
                } else if (tries) {
                    new_vma->start = 0;
                    new_vma->end = len;
                }
                const uint64_t af = irq_save();
                placed = vma_add(me, new_vma);
                if (placed == 0) {
                    target_addr = new_vma->start;
                    if (is_device) memcpy(&shared_copy, new_vma, sizeof(shared_copy));
                }
                irq_restore(af);
            }
            if (placed != 0) {
                new_vma->next = NULL;
                vma_free_list(new_vma);
                regs->eax = (uint64_t) -ENOMEM;
                break;
            }

            if (is_device && file && file->ops && file->ops->mmap) {
                int mr = file->ops->mmap(file, &shared_copy);
                if (mr != 0) {
                    vma_unmap_range(me, target_addr, len);
                    regs->eax = (uint64_t) mr;
                    break;
                }
            }

            /* Pre-allocate and map frames for MAP_SHARED | MAP_ANON */
            if ((vma_flags & (VMA_FLAG_ANON | VMA_FLAG_SHARED)) == (VMA_FLAG_ANON | VMA_FLAG_SHARED)) {
                uint32_t pte_flags = PAGE_PRESENT | PAGE_USER;
                if (prot & PROT_WRITE) pte_flags |= PAGE_WRITE;
                int owner = me->agent_id;
#ifdef MYOS_MUTATE_MEM_SHARED
                owner = 0;
#endif
                int alloc_fail = 0;
                for (uint64_t va = target_addr; va < target_addr + len; va += 4096) {
                    uint64_t fp = pmm_alloc_agent_frame(owner, "memory: shared anonymous page");
                    if (!fp) {
                        alloc_fail = 1;
                        break;
                    }
                    memset(P2V(fp), 0, FRAME_SIZE);
                    if (vmm_map_page(&me->as, va, fp, pte_flags) != 0) {
                        pmm_unref(fp);
                        alloc_fail = 1;
                        break;
                    }
                }
                if (alloc_fail) {
                    vma_unmap_range(me, target_addr, len);
                    regs->eax = (uint64_t) -ENOMEM;
                    break;
                }
            }

#ifndef MYOS_MUTATE_FLOW_MMAP
            if (file && tmpfs_is_tmpfs_vnode(file)) {
                tmpfs_node_t* node = file->fs_data;
                flow_taint_process(me, __atomic_load_n(&node->flow_labels, __ATOMIC_RELAXED));
            }
#endif
            regs->eax = target_addr;
            break;
        }

        case SYS_MUNMAP: {
            uint64_t addr = regs->ebx;
            uint64_t len  = regs->ecx;
            process_t* me = scheduler_current();

            if ((addr & 0xFFFu) || len == 0) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }
            int r = vma_unmap_range(me, addr, len);
            regs->eax = (uint64_t) r;
            break;
        }

        case SYS_MPROTECT: {
            uint64_t addr = regs->ebx;
            uint64_t len  = regs->ecx;
            int prot      = (int) regs->edx;
            process_t* me = scheduler_current();

            if ((addr & 0xFFFu) || len == 0) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }
            int r = vma_mprotect(me, addr, len, prot);
            regs->eax = (uint64_t) r;
            break;
        }

        case SYS_IOCTL: {
            int fd = (int) regs->ebx;
            unsigned long req = (uint32_t) regs->ecx;
            void* argp = (void*) regs->edx;

            process_t* me = scheduler_current();
            open_file_t* of = fd_get_ref(me, fd);
            if (!of) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            if (req == 0x5451 /* FIOCLEX */ || req == 0x5450 /* FIONCLEX */) {
                me->fd_flags[fd] = (req == 0x5451) ? FD_CLOEXEC : 0;
                open_file_unref(of);
                regs->eax = 0;
                break;
            }
            if (req == 0x5421 /* FIONBIO */) {
                int val = 0;
                if (!argp || copy_from_user(&val, argp, sizeof(int)) != 0) {
                    open_file_unref(of);
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
                if (val) of->flags |= (O_NONBLOCK | O_NONBLOCK_LINUX);
                else of->flags &= ~(O_NONBLOCK | O_NONBLOCK_LINUX);
                if (of->type == OPEN_FILE_SOCKET && of->sock) {
                    socket_t* so = (socket_t*) of->sock;
                    if (val) so->flags |= SOCK_NONBLOCK;
                    else so->flags &= ~(SOCK_NONBLOCK | O_NONBLOCK_LINUX);
                }
                open_file_unref(of);
                regs->eax = 0;
                break;
            }
            int ret;
            if (of->vnode && of->vnode->ops && of->vnode->ops->ioctl) {
                ret = of->vnode->ops->ioctl(of->vnode, req, argp);
            } else if (of->type != OPEN_FILE_CONSOLE || !of->vnode || !devfs_is_tty_vnode(of->vnode)) {
                ret = -ENOTTY;
            } else {
                ret = tty_ioctl(global_tty, req, argp);
            }
            open_file_unref(of);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_TCGETATTR: {
            int fd = (int) regs->ebx;
            void* argp = (void*) regs->ecx;

            process_t* me = scheduler_current();
            open_file_t* of = fd_get_ref(me, fd);
            if (!of) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            int ret;
            if (of->vnode && of->vnode->ops && of->vnode->ops->ioctl) {
                ret = of->vnode->ops->ioctl(of->vnode, TCGETS, argp);
            } else if (of->type != OPEN_FILE_CONSOLE || !of->vnode || !devfs_is_tty_vnode(of->vnode)) {
                ret = -ENOTTY;
            } else {
                ret = tty_ioctl(global_tty, TCGETS, argp);
            }
            open_file_unref(of);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_TCSETATTR: {
            int fd = (int) regs->ebx;
            int opt = (int) regs->ecx;
            void* argp = (void*) regs->edx;

            process_t* me = scheduler_current();
            open_file_t* of = fd_get_ref(me, fd);
            if (!of) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            unsigned long req = (opt == 0 ? TCSETS : (opt == 1 ? TCSETSW : TCSETSF));
            int ret;
            if (of->vnode && of->vnode->ops && of->vnode->ops->ioctl) {
                ret = of->vnode->ops->ioctl(of->vnode, req, argp);
            } else if (of->type != OPEN_FILE_CONSOLE || !of->vnode || !devfs_is_tty_vnode(of->vnode)) {
                ret = -ENOTTY;
            } else {
                ret = tty_ioctl(global_tty, req, argp);
            }
            open_file_unref(of);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_SETPGID: {
            int pid = (int) regs->ebx;
            int pgid = (int) regs->ecx;
            process_t* me = scheduler_current();
            if (!me) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }

            process_t* target = (pid == 0 || pid == me->pid) ? me : process_find_by_pid(pid);
            if (!target) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }

            if (me->agent_id > 0 && target->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "setpgid outside sandbox denied");
                regs->eax = (uint32_t) -EPERM;
                break;
            }

            if (target != me && target->ppid != me->pid) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }

            if (pgid < 0) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            if (pgid == 0) pgid = target->pid;

            if (me->agent_id > 0) {
                process_t* pleader = process_find_by_pid(pgid);
                if (!pleader || pleader->agent_id != me->agent_id) {
                    regs->eax = (uint32_t) -EPERM;
                    break;
                }
            }

            target->pgid = pgid;
            regs->eax = 0;
            break;
        }

        case SYS_GETPGID: {
            int pid = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (!me) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
            process_t* target = (pid == 0) ? me : process_find_by_pid(pid);
            if (!target) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
#ifndef MYOS_MUTATE_GETPGID_GETSID
            if (me->agent_id > 0 && target->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "getpgid outside sandbox denied");
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
#endif
            regs->eax = (uint32_t) target->pgid;
            break;
        }

        case SYS_GETPPID: {
            process_t* me = scheduler_current();
            regs->eax = (uint32_t)(me ? me->ppid : 0);
            break;
        }

        case SYS_GETSID: {
            int pid = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (!me) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
            process_t* target = (pid == 0) ? me : process_find_by_pid(pid);
            if (!target) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
#ifndef MYOS_MUTATE_GETPGID_GETSID
            if (me->agent_id > 0 && target->agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "getsid outside sandbox denied");
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
#endif
            regs->eax = (uint32_t) target->sid;
            break;
        }

        case SYS_SETSID: {
            process_t* me = scheduler_current();
            if (!me) {
                regs->eax = (uint32_t) -ESRCH;
                break;
            }
            if (me->pgid == me->pid) {
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            me->sid = me->pid;
            me->pgid = me->pid;
            regs->eax = (uint32_t) me->sid;
            break;
        }

        case SYS_KILL: {
            int pid = (int) regs->ebx;
            int sig = (int) regs->ecx;
            regs->eax = (uint32_t) sys_kill(pid, sig);
            break;
        }

        case SYS_SIGACTION: {
            int sig = (int) regs->ebx;
            const struct sigaction* act = (const struct sigaction*) regs->ecx;
            struct sigaction* oldact = (struct sigaction*) regs->edx;
            regs->eax = (uint32_t) sys_sigaction(sig, act, oldact);
            break;
        }

        case SYS_SIGPROCMASK: {
            int how = (int) regs->ebx;
            const sigset_t* set = (const sigset_t*) regs->ecx;
            sigset_t* oldset = (sigset_t*) regs->edx;
            regs->eax = (uint32_t) sys_sigprocmask(how, set, oldset);
            break;
        }

        case SYS_SIGRETURN: {
            int sret = sys_sigreturn(regs->raw);
            if (sret == 0) {
                regs->preserve_rax = 1;
            } else {
                regs->eax = (uint32_t) sret;
            }
            break;
        }

        case SYS_PAUSE: {
            regs->eax = (uint32_t) sys_pause();
            break;
        }

        case SYS_ALARM: {
            unsigned int sec = (unsigned int) regs->ebx;
            regs->eax = (uint32_t) sys_alarm(sec);
            break;
        }

        case SYS_TIME: {
            uint32_t* tloc = (uint32_t*) regs->ebx;
            uint32_t cur = rtc_get_epoch();
            if (tloc) {
                int err = validate_user_buffer(tloc, sizeof(uint32_t), 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
                copy_to_user(tloc, &cur, sizeof(uint32_t));
            }
            regs->eax = cur;
            break;
        }

        case SYS_GETTIMEOFDAY: {
            /* Two 32-bit numbers, not as in Linux: programs linked with libmyos so far have room for no more.
             * C libraries of Linux do not come here, they use clock_gettime or the library of src/vdso. */
            struct short_timeval { uint32_t tv_sec, tv_usec; };
            struct short_timeval* tv = (struct short_timeval*) regs->ebx;
            struct timezone* tz = (struct timezone*) regs->ecx;
            if (tv) {
                int err = validate_user_buffer(tv, sizeof(*tv), 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
                const uint64_t ns = clock_ns();
                struct short_timeval ktv = { (uint32_t)(clock_real_sec() + ns / NS_PER_SEC), (uint32_t)(ns % NS_PER_SEC / 1000u) };
                copy_to_user(tv, &ktv, sizeof(ktv));
            }
            if (tz) {
                int err = validate_user_buffer(tz, sizeof(struct timezone), 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
                struct timezone ktz = { 0, 0 };
                copy_to_user(tz, &ktz, sizeof(struct timezone));
            }
            regs->eax = 0;
            break;
        }

        case SYS_CLOCK_GETTIME: {
            int clk_id = (int) regs->ebx;
            struct timespec* tp = (struct timespec*) regs->ecx;
            int err = validate_user_buffer(tp, sizeof(struct timespec), 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            const uint64_t ns = clock_ns();
            struct timespec ktp;
            if (clk_id == CLOCK_REALTIME || clk_id == 5 /* CLOCK_REALTIME_COARSE */) {
                ktp.tv_sec = clock_real_sec() + ns / NS_PER_SEC;
                ktp.tv_nsec = ns % NS_PER_SEC;
            } else if (clk_id == CLOCK_MONOTONIC || clk_id == 4 /* CLOCK_MONOTONIC_RAW */ ||
                       clk_id == 6 /* CLOCK_MONOTONIC_COARSE */ || clk_id == 7 /* CLOCK_BOOTTIME */) {
                ktp.tv_sec = ns / NS_PER_SEC;
                ktp.tv_nsec = ns % NS_PER_SEC;
            } else if (clk_id == 2 /* CLOCK_PROCESS_CPUTIME_ID */) {
                process_t* cur = scheduler_current();
                uint32_t pticks = (cur && cur->group) ? cur->group->cpu_ticks_total : (cur ? cur->cpu_ticks : 0);
                ktp.tv_sec = pticks / 100u;
                ktp.tv_nsec = (pticks % 100u) * 10000000u;
            } else if (clk_id == 3 /* CLOCK_THREAD_CPUTIME_ID */) {
                process_t* cur = scheduler_current();
                uint32_t tticks = cur ? cur->cpu_ticks : 0;
                ktp.tv_sec = tticks / 100u;
                ktp.tv_nsec = (tticks % 100u) * 10000000u;
            } else {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            copy_to_user(tp, &ktp, sizeof(struct timespec));
            regs->eax = 0;
            break;
        }

        case SYS_NANOSLEEP: {
            const struct timespec* req = (const struct timespec*) regs->ebx;
            struct timespec* rem = (struct timespec*) regs->ecx;
            int err = validate_user_buffer(req, sizeof(struct timespec), 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            struct timespec kreq;
            copy_from_user(&kreq, req, sizeof(struct timespec));
            if (kreq.tv_nsec >= 1000000000u) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            if (kreq.tv_sec < 0) { regs->eax = (uint32_t) -EINVAL; break; }
            regs->eax = (uint32_t) finish_sleep(clock_deadline((uint64_t) kreq.tv_sec, (uint64_t) kreq.tv_nsec), rem);
            break;
        }

        case SYS_NICE: {
            int inc = (int) regs->ebx;
            process_t* me = scheduler_current();
#ifndef MYOS_MUTATE_NICE
            if (me && me->agent_id > 0 && inc < 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "nice priority boost denied");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
#endif
            me->nice += inc;
            if (me->nice < -20) me->nice = -20;
            if (me->nice > 19) me->nice = 19;
            regs->eax = (uint32_t) me->nice;
            break;
        }

        case __NR_mount:
        case __NR_umount2: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "mount denied inside agent sandbox");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int is_mount = regs->eax == __NR_mount;
            const char* user[4] = { (const char*) regs->ebx, (const char*) regs->ecx, (const char*) regs->edx, (const char*) regs->edi };
            char* text[4] = { 0, 0, 0, 0 };
            int err = 0;
            for (int i = 0; i < (is_mount ? 4 : 1) && err == 0; i++) {
                if (!user[i] && i != (is_mount ? 1 : 0)) continue;
                err = validate_user_string(user[i]);
                if (err != 0) break;
                text[i] = kmalloc(PATH_MAX);
                if (!text[i]) { err = -ENOMEM; break; }
                strncpy(text[i], user[i], PATH_MAX - 1);
                text[i][PATH_MAX - 1] = '\0';
            }
            if (err == 0) {
                char* full = kmalloc(PATH_MAX);
                if (!full) {
                    err = -ENOMEM;
                } else {
                    vfs_path_canonical(text[is_mount ? 1 : 0], me ? me->cwd : "/", full, PATH_MAX);
                    if (is_mount) {
                        /* A relative image path also starts at the caller's directory */
                        char* source = text[0] ? kmalloc(PATH_MAX) : 0;
                        if (source) vfs_path_canonical(text[0], me ? me->cwd : "/", source, PATH_MAX);
                        err = filesystem_mount(source, full, text[2], (int) (regs->esi & 1), text[3]); /* MS_RDONLY */
                        if (source) kfree(source);
                    } else {
                        err = filesystem_unmount(full);
                    }
                    kfree(full);
                }
            }
            for (int i = 0; i < 4; i++) if (text[i]) kfree(text[i]);
            regs->eax = (uint32_t) err;
            break;
        }

        case SYS_REBOOT: {
            process_t* me = scheduler_current();
#ifndef MYOS_MUTATE_REBOOT
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "reboot denied inside agent sandbox");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
#endif
            (void) me;
            uint32_t magic1 = regs->ebx;
            uint32_t magic2 = regs->ecx;
            uint32_t cmd = regs->edx;

            if (magic1 != 0xfee1dead ||
                (magic2 != 672274793 && magic2 != 0x28121969 && magic2 != 0x05121996 &&
                 magic2 != 0x16041998 && magic2 != 0x20112000)) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            extern void kernel_reboot(uint32_t cmd);
            kernel_reboot(cmd);
            regs->eax = 0;
            break;
        }

        case SYS_POLL:
        do_poll_common: {
            struct pollfd* user_fds = (struct pollfd*) regs->ebx;
            uint32_t nfds = (uint32_t) regs->ecx;
            int timeout = (int) regs->edx;

            if (nfds > MAX_POLL_CHANNELS) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            if (nfds > 0) {
                if (!user_fds) {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
                int err = validate_user_buffer(user_fds, nfds * sizeof(struct pollfd), 1);
                if (err != 0) {
                    regs->eax = (uint32_t) err;
                    break;
                }
            }

            process_t* me = scheduler_current();

            const uint64_t deadline = timeout > 0 ? clock_deadline(0, (uint64_t)timeout * 1000000U) : 0;

            struct pollfd kfds[MAX_POLL_CHANNELS];
            if (nfds > 0) {
                if (copy_from_user(kfds, user_fds, nfds * sizeof(struct pollfd)) != 0) {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
            }

            int ret_val = 0;

            for (;;) {
                if (signal_has_deliverable(me)) {
                    ret_val = -EINTR;
                    break;
                }

                me->num_poll_channels = 0;
                int ready_count = 0;

                uint64_t poll_wake_seq = scheduler_wake_epoch();
                for (uint32_t i = 0; i < nfds; i++) {
                    kfds[i].revents = 0;
                    int fd = kfds[i].fd;
                    if (fd < 0) {
                        continue;
                    }
                    if (fd >= MAX_FDS || !me->fds[fd]) {
                        kfds[i].revents = POLLNVAL;
                        ready_count++;
                        continue;
                    }

                    open_file_t* of = me->fds[fd];
                    void* chan = 0;
                    short rev = vfs_poll(of, kfds[i].events, &chan);
                    rev &= (kfds[i].events | POLLERR | POLLHUP | POLLNVAL);
                    kfds[i].revents = rev;
                    if (rev != 0) {
                        ready_count++;
                    } else if (chan && me->num_poll_channels < MAX_POLL_CHANNELS) {
                        int already = 0;
                        for (int c = 0; c < me->num_poll_channels; c++) {
                            if (me->poll_channels[c] == chan) {
                                already = 1;
                                break;
                            }
                        }
                        if (!already) {
                            me->poll_channels[me->num_poll_channels++] = chan;
                        }
                    }
                }

                if (ready_count > 0) {
                    ret_val = ready_count;
                    break;
                }

                if (timeout == 0) {
                    ret_val = 0;
                    break;
                }

                if (timeout > 0) {
                    if (clock_ns() >= deadline) {
                        ret_val = 0;
                        break;
                    }
                }

                /* Need to wait atomically against concurrent wakeups */
                MIGHT_SLEEP("sys_poll");
                STRESS_PREEMPT("poll_before_sleep", 8);
                uint64_t pf = irq_save();
                if (scheduler_wake_epoch() != poll_wake_seq || signal_has_deliverable(me)) {
                    irq_restore(pf);
                    continue;
                }
                if (timeout > 0) {
                    if (clock_ns() >= deadline) {
                        irq_restore(pf);
                        ret_val = 0;
                        break;
                    }
                    timer_sleep_until(me, deadline);
                    if (me->num_poll_channels < MAX_POLL_CHANNELS) {
                        me->poll_channels[me->num_poll_channels++] = &me->sleep_deadline;
                    }
                }

                scheduler_sleep_poll_irq(pf);

                if (timeout > 0) {
                    timer_sleep_dequeue(me);
                }

                /* Check timeout again after waking */
                if (timeout > 0 && clock_ns() >= deadline) {
                    ready_count = 0;
                    for (uint32_t i = 0; i < nfds; i++) {
                        kfds[i].revents = 0;
                        int fd = kfds[i].fd;
                        if (fd < 0) continue;
                        if (fd >= MAX_FDS || !me->fds[fd]) {
                            kfds[i].revents = POLLNVAL;
                            ready_count++;
                            continue;
                        }
                        short rev = vfs_poll(me->fds[fd], kfds[i].events, 0);
                        rev &= (kfds[i].events | POLLERR | POLLHUP | POLLNVAL);
                        kfds[i].revents = rev;
                        if (rev != 0) ready_count++;
                    }
                    ret_val = ready_count;
                    break;
                }
            }

            me->num_poll_channels = 0;

            if (nfds > 0 && ret_val >= 0) {
                if (copy_to_user(user_fds, kfds, nfds * sizeof(struct pollfd)) != 0) {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
            }

            regs->eax = (uint32_t) ret_val;
            break;
        }

        case SYS_MSYNC: {
            if ((regs->ebx & 0xFFFu) || (regs->edx & ~7ULL) || (regs->edx & 5) == 5) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }
            /* MS_SYNC: everything, as fsync */
            regs->eax = (regs->edx & 4) ? (uint64_t) (int64_t) filesystem_sync_all() : 0;
            break;
        }

        case SYS_SOCKET: {
            int domain = (int) regs->ebx;
            int type = (int) regs->ecx;
            int protocol = (int) regs->edx;

            int flags = type & ~0xF;
            type = type & 0xF;

            if (domain != AF_UNIX && (domain != AF_INET || !CONFIG_NET)) {
                regs->eax = (uint32_t) -EAFNOSUPPORT;
                break;
            }
            if (domain == AF_UNIX && type != SOCK_STREAM) {
                regs->eax = (uint32_t) -EPROTONOSUPPORT;
                break;
            }
            if (domain == AF_INET && type != SOCK_STREAM && type != SOCK_DGRAM &&
                !(type == SOCK_RAW && protocol == 1 /* IPPROTO_ICMP */)) {
                regs->eax = (uint32_t) -EPROTONOSUPPORT;
                break;
            }

            process_t* me = scheduler_current();

            /* Agent socket restriction: default-deny.
             * An agent process (p->agent_id > 0) calling socket(AF_INET, ...)
             * gets -EACCES unless it holds CAP_NET_RAW_INET (strictly audited).
             */
            if (domain == AF_INET && me && me->agent_id > 0) {
                agent_t* ag = agent_get_by_id(me->agent_id);
                if (!ag || !(ag->caps.mask & CAP_NET_RAW_INET)) {
                    agent_audit_log(me->agent_id, AUDIT_EVENT_NET_DENIED, "socket_af_inet_denied");
                    regs->eax = (uint32_t) -EACCES;
                    break;
                }
            }

            int slot = alloc_fd_slot_from(me, 0);
            if (slot < 0) {
                regs->eax = (uint32_t) slot;
                break;
            }
            if (me->agent_id > 0) {
                int berr = agent_charge_open_fd(me->agent_id);
                if (berr < 0) { regs->eax = (uint32_t) berr; break; }
            }

            socket_t* s = socket_alloc(domain, type, protocol);
            if (!s) {
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint32_t) -ENOMEM;
                break;
            }

            int of_flags = O_RDWR;
            if (flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX)) {
                of_flags |= O_NONBLOCK;
                s->flags |= SOCK_NONBLOCK;
            }
            open_file_t* of = open_file_alloc(OPEN_FILE_SOCKET, NULL, of_flags);
            if (!of) {
                socket_unref(s);
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint32_t) -ENFILE;
                break;
            }
            of->sock = s;
            of->owner_agent_id = me->agent_id;

            me->fds[slot] = of;
            me->fd_flags[slot] = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
            regs->eax = (uint32_t) slot;
            break;
        }

        case SYS_BIND: {
            int fd = (int) regs->ebx;
            const struct sockaddr* uaddr = (const struct sockaddr*) regs->ecx;
            uint32_t addrlen = (uint32_t) regs->edx;

            if (addrlen < sizeof(sa_family_t) || addrlen > sizeof(struct sockaddr_un) + 128) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            int err = validate_user_buffer(uaddr, addrlen, 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            struct sockaddr_un kun;
            memset(&kun, 0, sizeof(kun));
            uint32_t to_copy = addrlen < sizeof(kun) ? addrlen : sizeof(kun);
            if (copy_from_user(&kun, uaddr, to_copy) != 0) {
                regs->eax = (uint32_t) -EFAULT;
                break;
            }
            kun.sun_path[sizeof(kun.sun_path) - 1] = '\0';

            process_t* me = scheduler_current();
            if (me->agent_id > 0) {
                if (kun.sun_family == 1) { /* AF_UNIX */
                    if (kstrstr(kun.sun_path, "approval.sock") ||
                        kstrstr(kun.sun_path, "intent.sock") ||
                        kstrstr(kun.sun_path, "display.sock")) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "bind to system socket denied");
                        regs->eax = (uint32_t) -EACCES;
                        break;
                    }
                    int aerr = agent_check_access(me, CAP_FS_WRITE, kun.sun_path, "bind");
                    if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
                } else if (kun.sun_family == 2) { /* AF_INET */
                    agent_t* ag = agent_get_by_id(me->agent_id);
                    if (!ag || (!(ag->caps.mask & CAP_NET_RAW_INET))) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "AF_INET bind denied: missing CAP_NET_RAW_INET");
                        regs->eax = (uint32_t) -EACCES;
                        break;
                    }
                }
            }

            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_bind((socket_t*) of->sock, uaddr, addrlen);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_LISTEN: {
            int fd = (int) regs->ebx;
            int backlog = (int) regs->ecx;

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_listen((socket_t*) of->sock, backlog);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_ACCEPT:
        case __NR_accept4: {
            int fd = (int) regs->ebx;
            struct sockaddr* uaddr = (struct sockaddr*) regs->ecx;
            uint32_t* uaddrlen = (uint32_t*) regs->edx;
            int flags = (regs->eax == __NR_accept4) ? (int) regs->esi : 0;
            if (regs->eax == __NR_accept4 && (flags & ~(SOCK_NONBLOCK | O_NONBLOCK_LINUX | SOCK_CLOEXEC))) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }

            if (uaddrlen) {
                int err = validate_user_buffer(uaddrlen, sizeof(uint32_t), 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
                if (*uaddrlen > 0 && uaddr) {
                    err = validate_user_buffer(uaddr, *uaddrlen, 1);
                    if (err != 0) { regs->eax = (uint32_t) err; break; }
                }
            }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }
            if (me) me->current_op_flags = of->flags;
            if (of->flags & (O_NONBLOCK | O_NONBLOCK_LINUX)) {
                flags |= SOCK_NONBLOCK;
            }
            if (flags & O_NONBLOCK_LINUX) {
                flags |= SOCK_NONBLOCK;
            }

            int slot = alloc_fd_slot_from(me, 0);
            if (slot < 0) {
                regs->eax = (uint32_t) slot;
                break;
            }

            socket_t* new_sock = NULL;
            int ret = socket_accept((socket_t*) of->sock, uaddr, uaddrlen, flags, &new_sock);
            if (ret != 0 || !new_sock) {
                regs->eax = (uint32_t) ret;
                break;
            }

            if (me->agent_id > 0) {
                int berr = agent_charge_open_fd(me->agent_id);
                if (berr < 0) {
                    socket_close(new_sock);
                    socket_unref(new_sock);
                    regs->eax = (uint32_t) berr;
                    break;
                }
            }

            int of_flags = O_RDWR;
            if (flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX)) {
                of_flags |= O_NONBLOCK;
                new_sock->flags |= SOCK_NONBLOCK;
            }
            open_file_t* new_of = open_file_alloc(OPEN_FILE_SOCKET, NULL, of_flags);
            if (!new_of) {
                socket_unref(new_sock);
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint32_t) -ENFILE;
                break;
            }
            new_of->sock = new_sock;
            new_of->owner_agent_id = me->agent_id;

            me->fds[slot] = new_of;
            me->fd_flags[slot] = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
            regs->eax = (uint32_t) slot;
            break;
        }

        case SYS_CONNECT: {
            int fd = (int) regs->ebx;
            const struct sockaddr* uaddr = (const struct sockaddr*) regs->ecx;
            uint32_t addrlen = (uint32_t) regs->edx;

            if (addrlen < sizeof(sa_family_t) || addrlen > sizeof(struct sockaddr_un) + 128) {
                regs->eax = (uint32_t) -EINVAL;
                break;
            }
            int err = validate_user_buffer(uaddr, addrlen, 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            struct sockaddr_un kun;
            memset(&kun, 0, sizeof(kun));
            uint32_t to_copy = addrlen < sizeof(kun) ? addrlen : sizeof(kun);
            if (copy_from_user(&kun, uaddr, to_copy) != 0) {
                regs->eax = (uint32_t) -EFAULT;
                break;
            }
            kun.sun_path[sizeof(kun.sun_path) - 1] = '\0';

            process_t* me = scheduler_current();
            if (me->agent_id > 0) {
                if (kun.sun_family == 1) { /* AF_UNIX */
                    if (kstrstr(kun.sun_path, "approval.sock")) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "connect to approval.sock denied");
                        regs->eax = (uint32_t) -EACCES;
                        break;
                    }
                    if (kstrstr(kun.sun_path, "intent.sock")) {
                        agent_t* ag = agent_get_by_id(me->agent_id);
                        if (!ag || (!(ag->caps.mask & (CAP_BUS_CALL | CAP_BUS_PROVIDE)))) {
                            agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "connect to intent.sock denied: missing CAP_BUS_*");
                            regs->eax = (uint32_t) -EACCES;
                            break;
                        }
                    }
                    if (kstrstr(kun.sun_path, "display.sock")) {
                        agent_t* ag = agent_get_by_id(me->agent_id);
                        if (!ag || (!(ag->caps.mask & (CAP_WINDOW | CAP_WINDOW_OBSERVE | CAP_WINDOW_ACT)))) {
                            agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "connect to display.sock denied: missing CAP_WINDOW_*");
                            regs->eax = (uint32_t) -EACCES;
                            break;
                        }
                    }
                    int aerr = agent_check_access(me, CAP_SOCKET_CONNECT, kun.sun_path, "connect");
                    if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
                } else if (kun.sun_family == 2) { /* AF_INET */
                    agent_t* ag = agent_get_by_id(me->agent_id);
                    if (!ag || (!(ag->caps.mask & (CAP_NET_RAW_INET | CAP_NET_HTTP)))) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "AF_INET connect denied: missing CAP_NET_*");
                        regs->eax = (uint32_t) -EACCES;
                        break;
                    }
                }
            }

            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }
            if (me) me->current_op_flags = of->flags;

            int ret = socket_connect((socket_t*) of->sock, uaddr, addrlen);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_SHUTDOWN: {
            int fd = (int) regs->ebx;
            int how = (int) regs->ecx;

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_shutdown((socket_t*) of->sock, how);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_GETSOCKNAME: {
            int fd = (int) regs->ebx;
            struct sockaddr* uaddr = (struct sockaddr*) regs->ecx;
            uint32_t* uaddrlen = (uint32_t*) regs->edx;

            if (!uaddr || !uaddrlen) {
                regs->eax = (uint32_t) -EFAULT;
                break;
            }
            int err = validate_user_buffer(uaddrlen, sizeof(uint32_t), 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = validate_user_buffer(uaddr, *uaddrlen, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_getsockname((socket_t*) of->sock, uaddr, uaddrlen);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_GETPEERNAME: {
            int fd = (int) regs->ebx;
            struct sockaddr* uaddr = (struct sockaddr*) regs->ecx;
            uint32_t* uaddrlen = (uint32_t*) regs->edx;

            if (!uaddr || !uaddrlen) {
                regs->eax = (uint32_t) -EFAULT;
                break;
            }
            int err = validate_user_buffer(uaddrlen, sizeof(uint32_t), 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = validate_user_buffer(uaddr, *uaddrlen, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_getpeername((socket_t*) of->sock, uaddr, uaddrlen);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_SOCKETPAIR: {
            int domain = (int) regs->ebx;
            int type = (int) regs->ecx;
            int protocol = (int) regs->edx;
            int* usv = (int*) regs->esi;

            int err = validate_user_buffer(usv, 2 * sizeof(int), 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            int flags = type & ~0xF;
            type = type & 0xF;

            if (domain != AF_UNIX) {
                regs->eax = (uint32_t) -EAFNOSUPPORT;
                break;
            }
            if (type != SOCK_STREAM) {
                regs->eax = (uint32_t) -EPROTONOSUPPORT;
                break;
            }

            process_t* me = scheduler_current();
            int fd0 = alloc_fd_slot_from(me, 0);
            int fd1 = (fd0 >= 0) ? alloc_fd_slot_from(me, fd0 + 1) : -1;
            if (fd0 < 0 || fd1 < 0) {
                regs->eax = (uint32_t) -EMFILE;
                break;
            }
            if (me->agent_id > 0) {
                int b0 = agent_charge_open_fd(me->agent_id);
                if (b0 < 0) { regs->eax = (uint32_t) b0; break; }
                int b1 = agent_charge_open_fd(me->agent_id);
                if (b1 < 0) { agent_uncharge_open_fd(me->agent_id); regs->eax = (uint32_t) b1; break; }
            }

            socket_t* s0 = NULL;
            socket_t* s1 = NULL;
            err = socket_pair(domain, type, protocol, &s0, &s1);
            if (err != 0 || !s0 || !s1) {
                if (me->agent_id > 0) { agent_uncharge_open_fd(me->agent_id); agent_uncharge_open_fd(me->agent_id); }
                regs->eax = (uint32_t) err;
                break;
            }

            int of_flags = O_RDWR;
            if (flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX)) of_flags |= O_NONBLOCK;
            open_file_t* of0 = open_file_alloc(OPEN_FILE_SOCKET, NULL, of_flags);
            open_file_t* of1 = open_file_alloc(OPEN_FILE_SOCKET, NULL, of_flags);
            if (!of0 || !of1) {
                if (of0) open_file_unref(of0);
                if (of1) open_file_unref(of1);
                socket_unref(s0);
                socket_unref(s1);
                if (me->agent_id > 0) { agent_uncharge_open_fd(me->agent_id); agent_uncharge_open_fd(me->agent_id); }
                regs->eax = (uint32_t) -ENFILE;
                break;
            }
            of0->sock = s0;
            of1->sock = s1;
            of0->owner_agent_id = me->agent_id;
            of1->owner_agent_id = me->agent_id;

            me->fds[fd0] = of0;
            me->fd_flags[fd0] = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
            me->fds[fd1] = of1;
            me->fd_flags[fd1] = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;

            usv[0] = fd0;
            usv[1] = fd1;
            regs->eax = 0;
            break;
        }

        case SYS_SENDTO: {
            int fd = (int) regs->ebx;
            const void* buf = (const void*) regs->ecx;
            uint32_t len = regs->edx;
            int flags = (int) regs->esi;
            const struct sockaddr* dest_addr = (const struct sockaddr*) regs->edi;
            uint32_t addrlen = (uint32_t) regs->ebp;

            int err = validate_user_buffer(buf, len, 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            if (dest_addr && addrlen > 0) {
                err = validate_user_buffer(dest_addr, addrlen, 0);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
            }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }
            if (me->agent_id > 0 && dest_addr && addrlen >= sizeof(sa_family_t)) {
                struct sockaddr_un kun;
                memset(&kun, 0, sizeof(kun));
                uint32_t to_copy = addrlen < sizeof(kun) ? addrlen : sizeof(kun);
                if (copy_from_user(&kun, dest_addr, to_copy) != 0) {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
                kun.sun_path[sizeof(kun.sun_path) - 1] = '\0';
                if (kun.sun_family == AF_UNIX) {
#ifndef MYOS_MUTATE_SENDTO_UNIX
                    if (kstrstr(kun.sun_path, "approval.sock") ||
                        kstrstr(kun.sun_path, "intent.sock") ||
                        kstrstr(kun.sun_path, "display.sock")) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "sendto protected unix socket denied");
                        regs->eax = (uint32_t) -EACCES;
                        break;
                    }
                    int aerr = agent_check_access(me, CAP_SOCKET_CONNECT, kun.sun_path, "sendto");
                    if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
#endif
                } else if (kun.sun_family == AF_INET) {
                    agent_t* ag = agent_get_by_id(me->agent_id);
                    if (!ag || !(ag->caps.mask & (CAP_NET_RAW_INET | CAP_NET_HTTP))) {
                        agent_audit_log(me->agent_id, AUDIT_EVENT_NET_DENIED, "AF_INET sendto denied");
                        regs->eax = (uint32_t) -EACCES;
                        break;
                    }
                }
            }
            if (me) me->current_op_flags = of->flags;

            int n = socket_sendto((socket_t*) of->sock, buf, len, flags, dest_addr, addrlen);
            regs->eax = (uint32_t) n;
            break;
        }

        case SYS_RECVFROM: {
            int fd = (int) regs->ebx;
            void* buf = (void*) regs->ecx;
            uint32_t len = regs->edx;
            int flags = (int) regs->esi;
            struct sockaddr* src_addr = (struct sockaddr*) regs->edi;
            uint32_t* u_addrlen = (uint32_t*) regs->ebp;

            int err = validate_user_buffer(buf, len, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            uint32_t addrlen = 0;
            if (src_addr && u_addrlen) {
                err = validate_user_buffer(u_addrlen, sizeof(uint32_t), 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
                addrlen = *u_addrlen;
                err = validate_user_buffer(src_addr, addrlen, 1);
                if (err != 0) { regs->eax = (uint32_t) err; break; }
            }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }
            if (me) me->current_op_flags = of->flags;

            int n = socket_recvfrom((socket_t*) of->sock, buf, len, flags, src_addr, u_addrlen ? &addrlen : NULL);
            if (n >= 0 && u_addrlen) {
                *u_addrlen = addrlen;
            }
            regs->eax = (uint32_t) n;
            break;
        }

        case SYS_SETSOCKOPT: {
            int fd = (int) regs->ebx;
            int level = (int) regs->ecx;
            int optname = (int) regs->edx;
            const void* optval = (const void*) regs->esi;
            uint32_t optlen = (uint32_t) regs->edi;

            int err = validate_user_buffer(optval, optlen, 0);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_setsockopt((socket_t*) of->sock, level, optname, optval, optlen);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_GETSOCKOPT: {
            int fd = (int) regs->ebx;
            int level = (int) regs->ecx;
            int optname = (int) regs->edx;
            void* optval = (void*) regs->esi;
            uint32_t* u_optlen = (uint32_t*) regs->edi;

            int err = validate_user_buffer(u_optlen, sizeof(uint32_t), 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = validate_user_buffer(optval, *u_optlen, 1);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int ret = socket_getsockopt((socket_t*) of->sock, level, optname, optval, u_optlen);
            regs->eax = (uint32_t) ret;
            break;
        }

        case 46: /* SYS_SENDMSG */
        case 47: /* SYS_RECVMSG */ {
            int sockfd = (int) regs->ebx;
            process_t* me = scheduler_current();
            if (sockfd < 0 || sockfd >= MAX_FDS || !me->fds[sockfd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }
            if (me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "sendmsg/recvmsg SCM_RIGHTS denied");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            /* SCM_RIGHTS / ancillary data passing is unsupported; return -EOPNOTSUPP */
            regs->eax = (uint32_t) -EOPNOTSUPP;
            break;
        }

        case 86:  /* SYS_LINK */
        case 265: /* SYS_LINKAT */ {
            int olddirfd = (regs->eax == 86) ? AT_FDCWD : (int) regs->ebx;
            const char* oldpath = (const char*) ((regs->eax == 86) ? regs->ebx : regs->ecx);
            int newdirfd = (regs->eax == 86) ? AT_FDCWD : (int) regs->edx;
            const char* newpath = (const char*) ((regs->eax == 86) ? regs->ecx : regs->esi);

            int err = validate_user_string(oldpath);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = validate_user_string(newpath);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            process_t* me = scheduler_current();
            const char* old_base = me->cwd;
            const char* new_base = me->cwd;
            err = resolve_dirfd_base(me, olddirfd, oldpath, &old_base);
            if (err != 0) { regs->eax = (uint32_t) err; break; }
            err = resolve_dirfd_base(me, newdirfd, newpath, &new_base);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char old_full[PATH_MAX], new_full[PATH_MAX];
            vfs_path_canonical(oldpath, old_base, old_full, sizeof(old_full));
            vfs_path_canonical(newpath, new_base, new_full, sizeof(new_full));

            if (me->agent_id > 0) {
                int aerr = agent_check_access(me, CAP_FS_READ, old_full, "link_old");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
                /* Writing through the new name changes the old file, so that needs the right to write it */
                aerr = agent_check_access(me, CAP_FS_WRITE, old_full, "link_old");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
                aerr = agent_check_access(me, CAP_FS_WRITE, new_full, "link_new");
                if (aerr < 0) { regs->eax = (uint32_t) aerr; break; }
            }

            /* tmpfs and file systems with a link op; FAT16 does not support hard links (-EPERM) */
            vnode_t* old_vn = 0;
            char old_canon[PATH_MAX], new_pcanon[PATH_MAX];
            old_canon[0] = '\0'; new_pcanon[0] = '\0';
            int follow_old = (regs->eax == 265 && (regs->edi & AT_SYMLINK_FOLLOW)) ? 1 : 0;
            int lret = vfs_resolve_path_ex(oldpath, old_base, &old_vn, follow_old, old_canon, sizeof(old_canon));
            if (lret != 0 || !old_vn) {
                regs->eax = (uint64_t) (lret ? lret : -ENOENT);
                break;
            }
            vnode_t* new_dir = 0;
            char new_name[NAME_MAX + 1];
            lret = vfs_resolve_parent_ex(newpath, new_base, &new_dir, new_name, sizeof(new_name), new_pcanon, sizeof(new_pcanon));
            if (lret != 0 || !new_dir) {
                vnode_unref(old_vn);
                regs->eax = (uint64_t) (lret ? lret : -ENOENT);
                break;
            }
            if (me->agent_id > 0) { /* again for where symbolic links led */
                char tc[PATH_MAX];
                vfs_path_canonical(new_name, new_pcanon[0] ? new_pcanon : new_base, tc, sizeof(tc));
                int aerr = agent_check_access(me, CAP_FS_READ, old_canon[0] ? old_canon : old_full, "link_old");
                if (aerr >= 0) aerr = agent_check_access(me, CAP_FS_WRITE, old_canon[0] ? old_canon : old_full, "link_old");
                if (aerr >= 0) aerr = agent_check_access(me, CAP_FS_WRITE, tc, "link_new");
                if (aerr < 0) {
                    vnode_unref(old_vn);
                    vnode_unref(new_dir);
                    regs->eax = (uint32_t) aerr;
                    break;
                }
            }
            if (tmpfs_is_tmpfs_vnode(old_vn) && tmpfs_is_tmpfs_vnode(new_dir)) {
                lret = tmpfs_link_vnode(old_vn, new_dir, new_name);
            } else if (old_vn->ops != new_dir->ops) {
                lret = -EXDEV;
            } else if (new_dir->ops && new_dir->ops->link) {
                lret = new_dir->ops->link(new_dir, new_name, old_vn);
            } else {
                lret = -EPERM;
            }
            vnode_unref(old_vn);
            vnode_unref(new_dir);
            regs->eax = (uint64_t) lret;
            break;
        }

        case __NR_flock: {
            int fd = (int) regs->ebx;
            int op = (int) regs->ecx;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint64_t) -EBADF;
                break;
            }
            int ret = flock_op(me->fds[fd], op);
            regs->eax = (uint64_t) ret;
            break;
        }

        case __NR_epoll_create:
        case __NR_epoll_create1: {
            int flags = 0;
            if (regs->eax == __NR_epoll_create) {
                int size = (int) regs->ebx;
                if (size <= 0) { regs->eax = (uint64_t) -EINVAL; break; }
            } else {
                flags = (int) regs->ebx;
                if (flags & ~EPOLL_CLOEXEC) { regs->eax = (uint64_t) -EINVAL; break; }
            }
            process_t* me = scheduler_current();
            int slot = alloc_fd_slot_from(me, 0);
            if (slot < 0) { regs->eax = (uint64_t) slot; break; }
            if (me->agent_id > 0) {
                int berr = agent_charge_open_fd(me->agent_id);
                if (berr < 0) { regs->eax = (uint64_t) berr; break; }
            }
            open_file_t* ep_of = NULL;
            int r = epoll_create_open_file(flags, &ep_of);
            if (r < 0 || !ep_of) {
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint64_t) (r < 0 ? r : -ENOMEM);
                break;
            }
            ep_of->owner_agent_id = me->agent_id;
            me->fds[slot] = ep_of;
            me->fd_flags[slot] = (flags & EPOLL_CLOEXEC) ? FD_CLOEXEC : 0;
            regs->eax = (uint64_t) slot;
            break;
        }

        case __NR_epoll_ctl: {
            int epfd = (int) regs->ebx;
            int op   = (int) regs->ecx;
            int fd   = (int) regs->edx;
            const struct epoll_event* uev = (const struct epoll_event*) regs->esi;
            process_t* me = scheduler_current();
            if (epfd < 0 || epfd >= MAX_FDS || !me->fds[epfd]) {
                regs->eax = (uint64_t) -EBADF;
                break;
            }
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint64_t) -EBADF;
                break;
            }
            struct epoll_event kev;
            memset(&kev, 0, sizeof(kev));
            if (op != EPOLL_CTL_DEL) {
                if (!uev || validate_user_buffer(uev, sizeof(struct epoll_event), 0) != 0) {
                    regs->eax = (uint64_t) -EFAULT;
                    break;
                }
                copy_from_user(&kev, uev, sizeof(kev));
            }
            int r = epoll_ctl_op(me->fds[epfd], op, fd, me->fds[fd], op != EPOLL_CTL_DEL ? &kev : NULL);
            regs->eax = (uint64_t) r;
            break;
        }

        case __NR_epoll_wait:
        case __NR_epoll_pwait: {
            int epfd = (int) regs->ebx;
            struct epoll_event* uevents = (struct epoll_event*) regs->ecx;
            int maxevents = (int) regs->edx;
            int timeout_ms = (int) regs->esi;
            process_t* me = scheduler_current();
            if (epfd < 0 || epfd >= MAX_FDS || !me->fds[epfd]) {
                regs->eax = (uint64_t) -EBADF;
                break;
            }
            if (maxevents <= 0 || maxevents > 256) {
                regs->eax = (uint64_t) -EINVAL;
                break;
            }
            if (!uevents || validate_user_buffer(uevents, (uint64_t)maxevents * sizeof(struct epoll_event), 1) != 0) {
                regs->eax = (uint64_t) -EFAULT;
                break;
            }
            if (regs->eax == __NR_epoll_pwait && regs->edi) {
                const sigset_t* usigmask = (const sigset_t*) regs->edi;
                size_t sigsetsize = (size_t) regs->ebp;
                if (sigsetsize != sizeof(sigset_t)) {
                    regs->eax = (uint64_t) -EINVAL;
                    break;
                }
                if (validate_user_buffer(usigmask, sizeof(sigset_t), 0) != 0) {
                    regs->eax = (uint64_t) -EFAULT;
                    break;
                }
                sigset_t kset = 0;
                copy_from_user(&kset, usigmask, sizeof(sigset_t));
                me->saved_sigmask = me->sig_blocked;
                me->has_saved_sigmask = 1;
                me->sig_blocked = kset & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
            }
            struct epoll_event* kevents = (struct epoll_event*) kmalloc((size_t)maxevents * sizeof(struct epoll_event));
            if (!kevents) {
                regs->eax = (uint64_t) -ENOMEM;
                break;
            }
            int n = epoll_wait_op(me->fds[epfd], kevents, maxevents, timeout_ms);
            if (n > 0) {
                if (copy_to_user(uevents, kevents, (size_t)n * sizeof(struct epoll_event)) != 0) {
                    kfree(kevents);
                    regs->eax = (uint64_t) -EFAULT;
                    break;
                }
            }
            kfree(kevents);
            regs->eax = (uint64_t) n;
            break;
        }

        case __NR_eventfd:
        case __NR_eventfd2: {
            uint32_t initval = (uint32_t) regs->ebx;
            int flags = (regs->eax == __NR_eventfd2) ? (int) regs->ecx : 0;
            process_t* me = scheduler_current();
            int slot = alloc_fd_slot_from(me, 0);
            if (slot < 0) { regs->eax = (uint64_t) slot; break; }
            if (me->agent_id > 0) {
                int berr = agent_charge_open_fd(me->agent_id);
                if (berr < 0) { regs->eax = (uint64_t) berr; break; }
            }
            open_file_t* of = NULL;
            int r = eventfd_create_open_file(initval, flags, &of);
            if (r < 0 || !of) {
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint64_t) (r < 0 ? r : -ENOMEM);
                break;
            }
            of->owner_agent_id = me->agent_id;
            me->fds[slot] = of;
            me->fd_flags[slot] = (flags & EFD_CLOEXEC) ? FD_CLOEXEC : 0;
            regs->eax = (uint64_t) slot;
            break;
        }

        case __NR_timerfd_create: {
            int clockid = (int) regs->ebx;
            int flags   = (int) regs->ecx;
            process_t* me = scheduler_current();
            int slot = alloc_fd_slot_from(me, 0);
            if (slot < 0) { regs->eax = (uint64_t) slot; break; }
            if (me->agent_id > 0) {
                int berr = agent_charge_open_fd(me->agent_id);
                if (berr < 0) { regs->eax = (uint64_t) berr; break; }
            }
            open_file_t* of = NULL;
            int r = timerfd_create_open_file(clockid, flags, &of);
            if (r < 0 || !of) {
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint64_t) (r < 0 ? r : -ENOMEM);
                break;
            }
            of->owner_agent_id = me->agent_id;
            me->fds[slot] = of;
            me->fd_flags[slot] = (flags & TFD_CLOEXEC) ? FD_CLOEXEC : 0;
            regs->eax = (uint64_t) slot;
            break;
        }

        case __NR_timerfd_settime: {
            int fd = (int) regs->ebx;
            int flags = (int) regs->ecx;
            const struct itimerspec* unew = (const struct itimerspec*) regs->edx;
            struct itimerspec* uold = (struct itimerspec*) regs->esi;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) { regs->eax = (uint64_t) -EBADF; break; }
            if (!unew || validate_user_buffer(unew, sizeof(struct itimerspec), 0) != 0) {
                regs->eax = (uint64_t) -EFAULT; break;
            }
            if (uold && validate_user_buffer(uold, sizeof(struct itimerspec), 1) != 0) {
                regs->eax = (uint64_t) -EFAULT; break;
            }
            struct itimerspec knew, kold;
            copy_from_user(&knew, unew, sizeof(knew));
            memset(&kold, 0, sizeof(kold));
            int r = timerfd_settime_of(me->fds[fd], flags, &knew, uold ? &kold : NULL);
            if (r == 0 && uold) {
                copy_to_user(uold, &kold, sizeof(kold));
            }
            regs->eax = (uint64_t) r;
            break;
        }

        case __NR_timerfd_gettime: {
            int fd = (int) regs->ebx;
            struct itimerspec* ucur = (struct itimerspec*) regs->ecx;
            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) { regs->eax = (uint64_t) -EBADF; break; }
            if (!ucur || validate_user_buffer(ucur, sizeof(struct itimerspec), 1) != 0) {
                regs->eax = (uint64_t) -EFAULT; break;
            }
            struct itimerspec kcur;
            memset(&kcur, 0, sizeof(kcur));
            int r = timerfd_gettime_of(me->fds[fd], &kcur);
            if (r == 0) copy_to_user(ucur, &kcur, sizeof(kcur));
            regs->eax = (uint64_t) r;
            break;
        }

        case __NR_signalfd:
        case __NR_signalfd4: {
            int ufd = (int) regs->ebx;
            const sigset_t* umask = (const sigset_t*) regs->ecx;
            size_t sizemask = (size_t) regs->edx;
            int flags = (regs->eax == __NR_signalfd4) ? (int) regs->esi : 0;
            if (sizemask != sizeof(sigset_t)) { regs->eax = (uint64_t) -EINVAL; break; }
            if (!umask || validate_user_buffer(umask, sizeof(sigset_t), 0) != 0) {
                regs->eax = (uint64_t) -EFAULT; break;
            }
            sigset_t kmask = 0;
            copy_from_user(&kmask, umask, sizeof(sigset_t));
            process_t* me = scheduler_current();
            if (ufd != -1) {
                if (ufd < 0 || ufd >= MAX_FDS || !me->fds[ufd]) { regs->eax = (uint64_t) -EBADF; break; }
                int r = signalfd_update_mask(me->fds[ufd], kmask, flags);
                regs->eax = (uint64_t) (r == 0 ? ufd : r);
                break;
            }
            int slot = alloc_fd_slot_from(me, 0);
            if (slot < 0) { regs->eax = (uint64_t) slot; break; }
            if (me->agent_id > 0) {
                int berr = agent_charge_open_fd(me->agent_id);
                if (berr < 0) { regs->eax = (uint64_t) berr; break; }
            }
            open_file_t* of = NULL;
            int r = signalfd_create_open_file(kmask, flags, &of);
            if (r < 0 || !of) {
                if (me->agent_id > 0) agent_uncharge_open_fd(me->agent_id);
                regs->eax = (uint64_t) (r < 0 ? r : -ENOMEM);
                break;
            }
            of->owner_agent_id = me->agent_id;
            me->fds[slot] = of;
            me->fd_flags[slot] = (flags & SFD_CLOEXEC) ? FD_CLOEXEC : 0;
            regs->eax = (uint64_t) slot;
            break;
        }

        case SYS_AGENT_CREATE: {
            const char* uname = (const char*) regs->ebx;
            const void* ucaps = (const void*) regs->ecx;
            const agent_budget_t* ubudget = (const agent_budget_t*) regs->edx;

            int err = validate_user_string(uname);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            uint32_t caps_len = sizeof(agent_caps_t);
            if (validate_user_buffer(ucaps, caps_len, 0) != 0) {
                if (validate_user_buffer(ucaps, sizeof(agent_caps_t) - sizeof(uint32_t), 0) == 0) {
                    caps_len = sizeof(agent_caps_t) - sizeof(uint32_t);
                } else if (validate_user_buffer(ucaps, sizeof(agent_caps_v4_t), 0) == 0) {
                    caps_len = sizeof(agent_caps_v4_t);
                } else if (validate_user_buffer(ucaps, sizeof(agent_caps_v3_t), 0) == 0) {
                    caps_len = sizeof(agent_caps_v3_t);
                } else {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
            }
            size_t budget_len = sizeof(agent_budget_t);
            if (validate_user_buffer(ubudget, budget_len, 0) != 0) {
                if (validate_user_buffer(ubudget, 6 * sizeof(uint32_t), 0) == 0) {
                    budget_len = 6 * sizeof(uint32_t);
                } else {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
            }

            char kname[AGENT_NAME_MAX];
            int i = 0;
            while (uname[i] && i < AGENT_NAME_MAX - 1) {
                kname[i] = uname[i];
                i++;
            }
            kname[i] = '\0';

            agent_caps_t* kcaps = (agent_caps_t*) kmalloc(sizeof(agent_caps_t));
            agent_budget_t* kbudget = (agent_budget_t*) kmalloc(sizeof(agent_budget_t));
            if (!kcaps || !kbudget) {
                if (kcaps) kfree(kcaps);
                if (kbudget) kfree(kbudget);
                regs->eax = (uint32_t) -ENOMEM;
                break;
            }
            memset(kcaps, 0, sizeof(*kcaps));
            const agent_caps_v4_t* v4 = (const agent_caps_v4_t*) ucaps;
            uint32_t off4 = *(const uint32_t*)((const char*)ucaps + 4);
            int is_v4 = 0;
            if (caps_len == sizeof(agent_caps_v4_t)) {
                is_v4 = 1;
            } else if ((v4->mask & (CAP_MEM_READ | CAP_MEM_WRITE)) == 0) {
                if (off4 >= 1 && off4 <= 8) {
                    is_v4 = 1;
                } else if (off4 == 0) {
                    if ((v4->num_fs_write >= 1 && v4->num_fs_write <= 8) ||
                        (v4->num_exec >= 1 && v4->num_exec <= 8) ||
                        (v4->num_connect >= 1 && v4->num_connect <= 8) ||
                        (v4->num_bus_call >= 1 && v4->num_bus_call <= 8) ||
                        (v4->num_bus_provide >= 1 && v4->num_bus_provide <= 8) ||
                        (v4->num_window_observe >= 1 && v4->num_window_observe <= 8) ||
                        (v4->num_window_act >= 1 && v4->num_window_act <= 8)) {
                        is_v4 = 1;
                    }
                }
            }
            if (is_v4) {
                kcaps->mask = v4->mask;
                kcaps->principal[0] = '\0';
                memcpy(&kcaps->num_fs_read, &v4->num_fs_read, sizeof(agent_caps_v4_t) - 4);
            } else if (caps_len == sizeof(agent_caps_v3_t)) {
                const agent_caps_v3_t* v3 = (const agent_caps_v3_t*) ucaps;
                kcaps->mask = v3->mask;
                kcaps->principal[0] = '\0';
                memcpy(&kcaps->num_fs_read, &v3->num_fs_read, 3096);
            } else {
                memcpy(kcaps, ucaps, caps_len);
            }

            memset(kbudget, 0, sizeof(*kbudget));
            memcpy(kbudget, ubudget, budget_len);

            process_t* me = scheduler_current();
            int ret = agent_create_kernel(kname, kcaps, kbudget, me->pid, me->agent_id);
            kfree(kcaps);
            kfree(kbudget);
            if (ret < 0 && (!me || me->agent_id == 0)) {
                serial_printf("[SYS_AGENT_CREATE] FAILED name='%s' ret=%d pid=%d parent=%d is_v4=%d caps_len=%u\n",
                              kname, ret, me ? me->pid : -1, me ? me->agent_id : -1, is_v4, caps_len);
            }
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_ATTACH: {
            process_t* me = scheduler_current();
#ifndef MYOS_MUTATE_1000_CALLER
            if (me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_ATTACH");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
#endif
            int agent_id = (int) regs->ebx;
            int ret = agent_attach_proc(agent_id, me);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_KILL: {
            process_t* me = scheduler_current();
            if (me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_KILL");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int agent_id = (int) regs->ebx;
            int ret = agent_kill_kernel(agent_id);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_SUSPEND: {
            process_t* me = scheduler_current();
            if (me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_SUSPEND");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int agent_id = (int) regs->ebx;
            int ret = agent_suspend_kernel(agent_id);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_RESUME: {
            process_t* me = scheduler_current();
            if (me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_RESUME");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int agent_id = (int) regs->ebx;
            int ret = agent_resume_kernel(agent_id);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_INFO: {
            process_t* me = scheduler_current();
            int agent_id = (int) regs->ebx;
            static agent_info_t s_kinfo;
            int ret = agent_get_info(agent_id, &s_kinfo);
            if (me->agent_id > 0 && agent_id != me->agent_id &&
                !(ret == 0 && s_kinfo.parent_agent_id == me->agent_id)) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_INFO");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            void* uinfo = (void*) regs->ecx;

            int version = 5;
            if (validate_user_buffer(uinfo, sizeof(agent_info_t), 1) != 0) {
                if (validate_user_buffer(uinfo, sizeof(agent_info_v4_t), 1) == 0) {
                    version = 4;
                } else if (validate_user_buffer(uinfo, sizeof(agent_info_v3_t), 1) == 0) {
                    version = 3;
                } else {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
            }

            if (ret == 0) {
                if (version == 5) {
                    memcpy(uinfo, &s_kinfo, sizeof(agent_info_t));
                } else if (version == 4) {
                    static agent_info_v4_t s_v4;
                    s_v4.id = s_kinfo.id;
                    memcpy(s_v4.name, s_kinfo.name, AGENT_NAME_MAX);
                    s_v4.owner_pid = s_kinfo.owner_pid;
                    s_v4.parent_agent_id = s_kinfo.parent_agent_id;
                    s_v4.state = s_kinfo.state;
                    s_v4.caps.mask = s_kinfo.caps.mask;
                    memcpy(&s_v4.caps.num_fs_read, &s_kinfo.caps.num_fs_read, 4132);
                    s_v4.budget = s_kinfo.budget;
                    s_v4.usage = s_kinfo.usage;
                    memcpy(uinfo, &s_v4, sizeof(s_v4));
                } else if (version == 3) {
                    static agent_info_v3_t s_v3;
                    s_v3.id = s_kinfo.id;
                    memcpy(s_v3.name, s_kinfo.name, AGENT_NAME_MAX);
                    s_v3.owner_pid = s_kinfo.owner_pid;
                    s_v3.parent_agent_id = s_kinfo.parent_agent_id;
                    s_v3.state = s_kinfo.state;
                    s_v3.caps.mask = s_kinfo.caps.mask;
                    memcpy(&s_v3.caps.num_fs_read, &s_kinfo.caps.num_fs_read, 3096);
                    s_v3.budget = s_kinfo.budget;
                    s_v3.usage = s_kinfo.usage;
                    memcpy(uinfo, &s_v3, sizeof(s_v3));
                }
            }
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_SOCK_PEERINFO: {
            int fd = (int) regs->ebx;
            void* upinfo = (void*) regs->ecx;

            int write_len = sizeof(peerinfo_t);
            if (validate_user_buffer(upinfo, write_len, 1) != 0) {
                if (validate_user_buffer(upinfo, sizeof(int) * 2, 1) == 0) {
                    write_len = sizeof(int) * 2;
                } else {
                    regs->eax = (uint32_t) -EFAULT;
                    break;
                }
            }

            process_t* me = scheduler_current();
            if (fd < 0 || fd >= MAX_FDS || !me->fds[fd]) {
                regs->eax = (uint32_t) -EBADF;
                break;
            }

            open_file_t* of = me->fds[fd];
            if (of->type != OPEN_FILE_SOCKET || !of->sock) {
                regs->eax = (uint32_t) -ENOTSOCK;
                break;
            }

            int pid_val = 0, agent_val = 0;
            char princ_val[32];
            princ_val[0] = '\0';
            int ret = socket_get_peerinfo(of->sock, &pid_val, &agent_val, princ_val);
            if (ret == 0) {
                peerinfo_t kinfo;
                kinfo.pid = pid_val;
                kinfo.agent_id = agent_val;
                for (size_t i = 0; i < sizeof(kinfo.principal); i++) {
                    kinfo.principal[i] = princ_val[i];
                    if (princ_val[i] == '\0') break;
                }
                kinfo.principal[sizeof(kinfo.principal) - 1] = '\0';
                memcpy(upinfo, &kinfo, write_len);
            }
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_BUS_DAEMON_REGISTER: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_BUS_DAEMON_REGISTER");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int ret = agent_bus_daemon_register(me);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AUDIT_APPEND: {
            process_t* me = scheduler_current();
            int agent_id = (int) regs->ebx;
            if (me->agent_id > 0 && agent_id != me->agent_id) {
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            uint32_t event_type = (uint32_t) regs->ecx;
            const char* udetail = (const char*) regs->edx;

            int err = validate_user_string(udetail);
            if (err != 0) { regs->eax = (uint32_t) err; break; }

            char kdetail[64];
            int i = 0;
            while (udetail[i] && i < (int)(sizeof(kdetail) - 1)) {
                kdetail[i] = udetail[i];
                i++;
            }
            kdetail[i] = '\0';

            int ret = agent_audit_append(agent_id, event_type, kdetail);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_CHARGE_TOKENS: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_CHARGE_TOKENS");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int agent_id = (int) regs->ebx;
            uint32_t tokens = (uint32_t) regs->ecx;
            int ret = agent_charge_tokens(agent_id, tokens);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_TOKENS_LEFT: {
            process_t* me = scheduler_current();
            int agent_id = (int) regs->ebx;
            if (me->agent_id > 0 && agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_TOKENS_LEFT");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int ret = agent_tokens_left(agent_id);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_MODEL_DAEMON_REGISTER: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_MODEL_DAEMON_REGISTER");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int ret = agent_model_daemon_register(me);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_KILLSWITCH_STATE: {
            process_t* me = scheduler_current();
            if (regs->ebx == 1 && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_KILLSWITCH_STATE");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int ret;
            if (regs->ebx == 1) {
                ret = agent_killswitch_toggle();
            } else {
                ret = agent_killswitch_active();
            }
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_CHARGE_NET: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_CHARGE_NET");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int agent_id = (int) regs->ebx;
            uint32_t bytes = (uint32_t) regs->ecx;
            int ret = agent_charge_net(agent_id, bytes);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_AGENT_NET_LEFT: {
            process_t* me = scheduler_current();
            int agent_id = (int) regs->ebx;
            if (me->agent_id > 0 && agent_id != me->agent_id) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_AGENT_NET_LEFT");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int ret = agent_net_left(agent_id);
            regs->eax = (uint32_t) ret;
            break;
        }

        case SYS_FLOW_QUERY: {
            process_t* me = scheduler_current();
            int fd = (int)regs->ebx;
            flow_labels_t labels;
            if (!me || !me->group || fd < -1 || fd >= MAX_FDS) {
                regs->eax = (uint64_t)-EBADF;
                break;
            }
            if (fd == -1) {
                labels = flow_process_labels(me);
            } else {
                open_file_t* of = fd_get_ref(me, fd);
                if (!of) { regs->eax = (uint64_t)-EBADF; break; }
                int result = flow_object_labels(of, &labels);
                open_file_unref(of);
                if (result) { regs->eax = (uint64_t)result; break; }
            }
            flow_labels_t* out = (flow_labels_t*)regs->ecx;
            if (!out || validate_user_buffer(out, sizeof(labels), 1) != 0 ||
                copy_to_user(out, &labels, sizeof(labels)) != 0) {
                regs->eax = (uint64_t)-EFAULT;
            } else {
                regs->eax = 0;
            }
            break;
        }
        case SYS_FLOW_ADD: {
            process_t* me = scheduler_current();
            if (!me || !me->group) { regs->eax = (uint64_t)-EINVAL; break; }
            flow_taint_process(me, (flow_labels_t)regs->ebx);
            regs->eax = 0;
            break;
        }

        case SYS_NET_DAEMON_REGISTER: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_NET_DAEMON_REGISTER");
                regs->eax = (uint32_t) -EPERM;
                break;
            }
            int ret = agent_net_daemon_register(me);
            regs->eax = (uint32_t) ret;
            break;
        }

#if defined(MYOS_TESTING) && MYOS_TESTING
        case SYS_TEST_HARDENING: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: SYS_TEST_HARDENING");
                regs->eax = (uint64_t) -EPERM;
                break;
            }
            int type = (int) regs->ebx;
            void* ptr = (void*) regs->ecx;
            if (type == 1) {
                if (!ptr || validate_user_buffer(ptr, 1, 0) != 0) {
                    regs->eax = (uint64_t) -EFAULT;
                } else {
                    regs->eax = (uint64_t) test_smap_behavior(ptr);
                }
            } else if (type == 2) {
                uint32_t rights = 0;
                uint64_t area_end;
                if (!ptr || validate_user_buffer(ptr, 1, 0) != 0 || !vma_rights(me, (uint64_t)ptr, &rights, &area_end) || !(rights & VMA_PROT_EXEC) || !vmm_virt_to_phys(&me->as, (uint64_t)ptr)) {
                    regs->eax = (uint64_t) -EFAULT;
                } else {
                    regs->eax = (uint64_t) test_smep_behavior(ptr);
                }
            } else if (type == 3) {
                regs->eax = (uint64_t) test_kmalloc_walk_bound();
            } else if (type == 4) {
                if ((uint64_t)ptr != 0x4B485034ULL) {
                    regs->eax = (uint64_t) -EINVAL;
                } else {
                    regs->eax = (uint64_t) test_kmalloc_isr_context();
                }
            } else if (type == 5) {
                regs->eax = (uint64_t) blkdev_run_malformed_fuzz();
            } else if (type == 6 || type == 7) {
                /* ptr -> uint64_t io[3] = { megabytes, out_read_ms, out_write_ms } */
                if (!ptr || validate_user_buffer(ptr, sizeof(uint64_t) * 3, 1) != 0) {
                    regs->eax = (uint64_t) -EFAULT;
                } else {
                    uint64_t io[3] = { 0, 0, 0 };
                    copy_from_user(io, ptr, sizeof(io));
                    uint64_t r_ms = 0, w_ms = 0;
                    int rc = blkdev_bench_seq_mb((uint32_t)io[0], (type == 7) ? 1 : 0, &r_ms, &w_ms);
                    io[1] = r_ms;
                    io[2] = w_ms;
                    copy_to_user(ptr, io, sizeof(io));
                    regs->eax = (uint64_t) rc;
                }
            } else {
                regs->eax = (uint64_t) -EINVAL;
            }
            break;
        }

        case 1099: {
            process_t* me = scheduler_current();
            if (me && me->agent_id > 0) {
                agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "restricted syscall: 1099");
                regs->eax = (uint64_t) -EPERM;
                break;
            }
            /* Debug syscall: test kernel stack overflow & guard page fault */
            serial_printf("[kstack-test] Invoking stack overflow recursion on PID %d...\n",
                          me_syscall_proc ? me_syscall_proc->pid : -1);
            trigger_stack_overflow(1);
            regs->eax = 0;
            break;
        }
#endif

        default: {
            regs->unimpl = 1;
            process_t* me = scheduler_current();
            uint64_t nr = regs->eax;
            int should_log = 1;
            if (me) {
                uint64_t bit = nr & 511ULL;
                uint64_t word = bit >> 6;
                uint64_t mask = 1ULL << (bit & 63ULL);
                if (me->logged_unimpl_syscalls[word] & mask) {
                    should_log = 0;
                } else {
                    me->logged_unimpl_syscalls[word] |= mask;
                }
                if (me->agent_id > 0) {
                    char detail[48];
                    const char* pfx = "unhandled_syscall_";
                    int di = 0;
                    while (pfx[di]) { detail[di] = pfx[di]; di++; }
                    uint64_t tmp_nr = nr;
                    char rev[24];
                    int ri = 0;
                    if (tmp_nr == 0) rev[ri++] = '0';
                    while (tmp_nr > 0 && ri < 20) {
                        rev[ri++] = (char)('0' + (tmp_nr % 10));
                        tmp_nr /= 10;
                    }
                    while (ri > 0 && di < 46) {
                        detail[di++] = rev[--ri];
                    }
                    detail[di] = '\0';
                    agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, detail);
                }
            }
            if (should_log) {
                serial_printf("[unimpl-syscall] pid=%d (%s) nr=%lu args=(0x%lx, 0x%lx, 0x%lx) returning -ENOSYS\n",
                              me ? me->pid : 0, me ? me->name : "kernel",
                              nr, regs->ebx, regs->ecx, regs->edx);
            }
            regs->eax = (uint64_t) -ENOSYS;
            break;
        }
    }

    if (me_syscall_proc) me_syscall_proc->current_syscall = 0;

    agent_killswitch_check_deferred();
    console_flush_deferred(0);
    STRESS_PREEMPT("syscall_exit", 16);

    /* Lock-sanity assertions: panic if a mutex is held at syscall return
       or if interrupts are disabled on return to user mode */
    kmutex_assert_none_held();
    scheduler_reap_zombie_threads();
    if ((regs->cs & 3) == 3 && (regs->rflags & 0x200) == 0) {
        serial_printf("\n*** KERNEL PANIC: interrupts disabled in user mode return frame (rflags=0x%016lx)! ***\n", regs->rflags);
        terminal_writestring("\n*** KERNEL PANIC: interrupts disabled in user mode return frame! ***\n");
        asm volatile ("cli");
        for (;;) asm volatile ("hlt");
    }
}

static __attribute__((noinline)) void dispatch(struct registers* raw_regs) {
    if (raw_regs->rflags & 0x200) {
        asm volatile ("sti");
    }
    agent_killswitch_check_deferred();

    struct syscall_args sa;
    sa.raw = raw_regs;
    sa.eax = raw_regs->rax;
    sa.cs = raw_regs->cs;
    sa.rflags = raw_regs->rflags;
    sa.unimpl = 0;
    sa.preserve_rax = 0;

    if (raw_regs->int_no == 128) {
        /* Legacy 32-bit int 0x80 register layout */
        sa.ebx = raw_regs->rbx;
        sa.ecx = raw_regs->rcx;
        sa.edx = raw_regs->rdx;
        sa.esi = raw_regs->rsi;
        sa.edi = raw_regs->rdi;
        sa.ebp = raw_regs->rbp;
    } else {
        /* Standard 64-bit AMD64 syscall register layout:
           arg1: %rdi, arg2: %rsi, arg3: %rdx, arg4: %r10, arg5: %r8, arg6: %r9 */
        sa.ebx = raw_regs->rdi;
        sa.ecx = raw_regs->rsi;
        sa.edx = raw_regs->rdx;
        sa.esi = raw_regs->r10;
        sa.edi = raw_regs->r8;
        sa.ebp = raw_regs->r9;
    }

    const syscall_policy_entry_t* pol = syscall_policy_lookup((uint32_t)sa.eax);
    if (pol && pol->policy_class == SC_POLICY_NONE) {
        serial_printf("[syscall-policy] REFUSED unclassed syscall %lu\n", (unsigned long)sa.eax);
#if defined(MYOS_TESTING) || defined(MYOS_STRESS)
        terminal_writestring("\n*** KERNEL PANIC [syscall]: unclassed syscall dispatched! ***\n");
        asm volatile ("cli");
        for (;;) asm volatile ("hlt");
#endif
        raw_regs->rax = (uint64_t)(int64_t)-EPERM;
        return;
    }

    /* Per-agent syscall allowlist enforcement (seccomp-like, kernel-enforced) */
    process_t* caller = scheduler_current();
    if (caller && !caller->is_kernel_task && caller->agent_id > 0 && pol) {
        agent_t* ag = agent_get_by_id(caller->agent_id);
        uint32_t prof = ag ? ag->caps.syscall_profile : AGENT_SC_PROFILE_STANDARD;
        if (prof > AGENT_SC_PROFILE_MAX) prof = AGENT_SC_PROFILE_STRICT;
        uint32_t pbit = 1U << prof;
        int deny_allowlist = ((pol->profile_mask & pbit) == 0);

        /* In readonly-research and no-network profiles, block all AF_INET socket operations */
        if (!deny_allowlist && (prof == AGENT_SC_PROFILE_READONLY_RESEARCH || prof == AGENT_SC_PROFILE_NO_NETWORK) &&
            pol->policy_class == SC_CLASS_NET) {
            if (sa.eax == SYS_SOCKET && (int)sa.ebx == AF_INET) {
                deny_allowlist = 1;
            } else if (sa.eax != SYS_SOCKET && sa.eax != SYS_SOCKETPAIR) {
                int sfd = (int)sa.ebx;
                if (sfd >= 0 && sfd < MAX_FDS && caller->fds[sfd] && caller->fds[sfd]->sock) {
                    socket_t* so = (socket_t*)caller->fds[sfd]->sock;
                    if (so->domain == AF_INET) deny_allowlist = 1;
                }
            }
        }

        /* In readonly-research and strict profiles, block mutating open/openat flags */
        if (!deny_allowlist && (prof == AGENT_SC_PROFILE_READONLY_RESEARCH || prof == AGENT_SC_PROFILE_STRICT)) {
            if (sa.eax == SYS_OPEN || sa.eax == SYS_OPENAT) {
                int oflags = (sa.eax == SYS_OPEN) ? (int)sa.ecx : (int)sa.edx;
                if (oflags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | 0x400 /* O_APPEND */)) {
                    deny_allowlist = 1;
                }
            }
        }
#ifdef MYOS_MUTATE_1000_CALLER
        if (sa.eax == SYS_AGENT_ATTACH) deny_allowlist = 0;
#endif
#ifdef MYOS_MUTATE_REBOOT
        if (sa.eax == SYS_REBOOT) deny_allowlist = 0;
#endif
#ifdef MYOS_MUTATE_SYSCALL_ALLOWLIST
        if (sa.eax != SYS_AGENT_ATTACH) deny_allowlist = 0;
#endif
        if (deny_allowlist) {
            char detail[64];
            ksnprintf(detail, sizeof(detail), "syscall_allowlist[%s]: %s (%u)",
                      agent_sc_profile_name(prof), pol->name, pol->nr);
            agent_audit_log(caller->agent_id, AUDIT_EVENT_DENIED, detail);
            raw_regs->rax = (uint64_t)(int64_t)-EPERM;
            if (prof == AGENT_SC_PROFILE_STRICT && (raw_regs->cs & 3) == 3) {
                sig_send(caller, SIGKILL);
                signal_handle_pending(raw_regs);
            }
            return;
        }
    }

    user_access_begin();
    if (pol && pol->handler) {
        pol->handler(&sa);
    } else {
        syscall_handler_internal(&sa);
    }
    user_access_end();

    if (!sa.unimpl && !pol) {
        serial_printf("[syscall-policy] PANIC/DENIED implemented syscall %lu missing from central policy table!\n",
                      (unsigned long)raw_regs->rax);
#if defined(MYOS_TESTING) || defined(MYOS_STRESS)
        terminal_writestring("\n*** KERNEL PANIC [syscall]: implemented syscall missing from policy table! ***\n");
        asm volatile ("cli");
        for (;;) asm volatile ("hlt");
#endif
        sa.eax = (uint32_t)-EPERM;
    }

    /* In 64-bit, sign-extend 32-bit negative return values (-1 .. -4095)
     * unless sys_sigreturn already restored the full 64-bit raw_regs->rax. */
    if (!sa.preserve_rax) {
        if ((int32_t)sa.eax < 0 && (int32_t)sa.eax >= -4095) {
            raw_regs->rax = (int64_t)(int32_t)sa.eax;
        } else {
            raw_regs->rax = sa.eax;
        }
    }

    /* Check deliverable signals & agent freeze state before returning to user mode */
    process_t* me = scheduler_current();
    if (me && !me->is_kernel_task && (raw_regs->cs & 3) == 3) {
        if (signal_has_deliverable(me)) {
            signal_handle_pending(raw_regs);
        }
        /* If suspended/killswitched while finishing an uninterruptible kmutex/IO wait, freeze immediately before ring 3 */
        while (me->agent_id > 0 && !agent_is_runnable(me->agent_id)) {
            if (me->sig_pending & (sigmask(SIGKILL) | sigmask(SIGTERM))) {
                break;
            }
            scheduler_yield();
        }
        if (signal_has_deliverable(me)) {
            signal_handle_pending(raw_regs);
        }
        if (me->has_saved_sigmask) {
            me->sig_blocked = me->saved_sigmask;
            me->has_saved_sigmask = 0;
        }
    }
}

#define MSR_EFER  0xC0000080
#define MSR_STAR  0xC0000081
#define MSR_LSTAR 0xC0000082
#define MSR_FMASK 0xC0000084

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t low, high;
    asm volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t low = val & 0xFFFFFFFF;
    uint32_t high = (val >> 32) & 0xFFFFFFFF;
    asm volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high));
}

extern void syscall_entry(void);

void syscall_install(void) {
    syscall_table_validate_or_panic();
#ifdef MYOS_LEGACY_INT80
    /* 1. Optional legacy vector 128 (int $0x80) in 64-bit IDT */
    idt_set_gate(128, (uint64_t) isr128, 0x08, 0xEE);
    register_interrupt_handler(128, &syscall_dispatch);
#endif

    /* Configure MSRs for the fast 64-bit `syscall` / `sysret` instruction:
       Enable SCE (System Call Extensions) in EFER */
    uint64_t efer = rdmsr(MSR_EFER);
    wrmsr(MSR_EFER, efer | 1ULL);

    /* STAR MSR:
       Bits 32..47: Kernel CS (0x08) -> SS is 0x10 (0x08 + 8)
       Bits 48..63: User CS / SS base (0x18) -> SS is 0x23, CS is 0x2B
    */
    wrmsr(MSR_STAR, ((uint64_t)0x18 << 48) | ((uint64_t)0x08 << 32));

    /* LSTAR MSR: Target entry point for 64-bit `syscall` */
    wrmsr(MSR_LSTAR, (uint64_t) syscall_entry);

    /* FMASK MSR: RFLAGS mask to clear on syscall entry (clear IF, TF, DF) */
    wrmsr(MSR_FMASK, 0x3F7FD5ULL);
}

#if CONFIG_TRACE
static __attribute__((noinline, cold)) void dispatch_traced(struct registers* regs) {
    const uint32_t nr = (uint32_t)regs->rax;
    TRACE(TR_SYSCALL, EV_SYSCALL, nr, regs->int_no == 128 ? regs->rbx : regs->rdi);
    const uint64_t t = rdtsc_cycles();
    dispatch(regs);
    if (static_key(KEY_STATS)) trace_syscall_done(nr, rdtsc_cycles() - t);
    TRACE(TR_SYSCALL, EV_SYSRET, nr, regs->rax);
}
#endif

void syscall_dispatch(struct registers* regs) {
#if CONFIG_TRACE
    if (static_key(KEY_SYSCALL)) {
        dispatch_traced(regs);
        return;
    }
#endif
    dispatch(regs);
}
