#include "filesystem.h"
#include "procfs.h"
#include "process.h"
#include "scheduler.h"
#include "timer.h"
#include "pmm.h"
#include "rtc.h"
#include "vma.h"
#include "errno.h"

#include "socket.h"
#include "pipe.h"
#include "epoll.h"
#include "futex.h"
#include "agent.h"
#include "flow.h"
#include "pci.h"
#include "netdev.h"
#include "arp.h"
#include "ipv4.h"
#include "tcp.h"
#include "udp.h"
#include "console.h"
#include "serial.h"
#include "kstack.h"
#include "io.h"
#include "kheap.h"
#include "kmutex.h"
#include "stress.h"
#include "bcache.h"
#include "pagecache.h"
#include "trace.h"

static vnode_t proc_root_vnode;
static vnode_t proc_meminfo_vnode;
static vnode_t proc_uptime_vnode;
static vnode_t proc_version_vnode;
static vnode_t proc_cpuinfo_vnode;
static vnode_t proc_stat_vnode;
static vnode_t proc_mounts_vnode;
static vnode_t proc_partitions_vnode;
static vnode_t proc_filesystems_vnode;
static vnode_t proc_global_cmdline_vnode;
static vnode_t proc_pci_vnode;
static vnode_t proc_kmutex_vnode;
static vnode_t proc_stress_vnode;
static vnode_t proc_net_dir_vnode;
static vnode_t proc_net_unix_vnode;
static vnode_t proc_net_dev_vnode;
static vnode_t proc_net_tcp_vnode;
static vnode_t proc_net_udp_vnode;
static vnode_t proc_net_arp_vnode;
static vnode_t proc_net_route_vnode;
static vnode_t proc_self_dir_vnode;
static vnode_t proc_self_status_vnode;
static vnode_t proc_self_cmdline_vnode;
static vnode_t proc_self_exe_vnode;
static vnode_t proc_self_maps_vnode;
static vnode_t proc_self_fd_dir_vnode;

static vnode_t proc_dir_vnodes[MAX_PROCESSES];
static vnode_t proc_status_vnodes[MAX_PROCESSES];
static vnode_t proc_cmdline_vnodes[MAX_PROCESSES];
static vnode_t proc_exe_vnodes[MAX_PROCESSES];
static vnode_t proc_maps_vnodes[MAX_PROCESSES];
static vnode_t proc_fd_dir_vnodes[MAX_PROCESSES];

static vnode_t proc_agents_dir_vnode;
static vnode_t proc_agent_dir_vnodes[MAX_AGENTS];
static vnode_t proc_agent_status_vnodes[MAX_AGENTS];
static vnode_t proc_agent_caps_vnodes[MAX_AGENTS];
static vnode_t proc_agent_budget_vnodes[MAX_AGENTS];

/* String formatting utilities */
static void append_char(char* buf, int* pos, int max, char c) {
    if (*pos < max - 1) {
        buf[(*pos)++] = c;
        buf[*pos] = '\0';
    }
}

static void append_str(char* buf, int* pos, int max, const char* s) {
    if (!s) return;
    while (*s && *pos < max - 1) {
        buf[(*pos)++] = *s++;
    }
    buf[*pos] = '\0';
}

static void append_uint(char* buf, int* pos, int max, uint32_t val) {
    char tmp[16];
    int i = 0;
    if (val == 0) {
        append_char(buf, pos, max, '0');
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10));
        val /= 10;
    }
    while (i > 0) {
        append_char(buf, pos, max, tmp[--i]);
    }
}

static void append_int(char* buf, int* pos, int max, int val) {
    if (val < 0) {
        append_char(buf, pos, max, '-');
        val = -val;
    }
    append_uint(buf, pos, max, (uint32_t)val);
}

static void append_uint_pad2(char* buf, int* pos, int max, uint32_t val) {
    if (val < 10) {
        append_char(buf, pos, max, '0');
    }
    append_uint(buf, pos, max, val);
}

static void append_hex(char* buf, int* pos, int max, uint32_t val, int width) {
    char tmp[16];
    const char hex_chars[] = "0123456789ABCDEF";
    for (int i = width - 1; i >= 0; i--) {
        tmp[i] = hex_chars[val & 0xF];
        val >>= 4;
    }
    for (int i = 0; i < width; i++) {
        append_char(buf, pos, max, tmp[i]);
    }
}

static int streq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == *b;
}

static int is_all_digits(const char* s) {
    if (!s || !*s) return 0;
    while (*s) {
        if (*s < '0' || *s > '9') return 0;
        s++;
    }
    return 1;
}

static int parse_int(const char* s) {
    int res = 0;
    while (*s >= '0' && *s <= '9') {
        res = res * 10 + (*s - '0');
        s++;
    }
    return res;
}

static int procfs_read_helper(const char* text, int len, uint32_t offset, uint8_t* buf, uint32_t count) {
    if (offset >= (uint32_t)len) return 0;
    uint32_t avail = (uint32_t)len - offset;
    if (count > avail) count = avail;
    for (uint32_t i = 0; i < count; i++) {
        buf[i] = (uint8_t)text[offset + i];
    }
    return (int)count;
}

/* /proc/meminfo */
static int proc_meminfo_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[832];
    int pos = 0;
    uint32_t total_frames = pmm_total_count();
    uint32_t free_frames  = pmm_free_frame_count();
    uint32_t total_kb     = total_frames * 4;
    uint32_t free_kb      = free_frames * 4;
    uint64_t bc_hits = 0, bc_misses = 0, bc_evict = 0, bc_bypass = 0;
    bcache_get_stats(&bc_hits, &bc_misses);
    bcache_get_ext_stats(&bc_evict, &bc_bypass);

    append_str(text, &pos, sizeof(text), "MemTotal:       ");
    append_uint(text, &pos, sizeof(text), total_kb);
    append_str(text, &pos, sizeof(text), " kB\nMemFree:        ");
    append_uint(text, &pos, sizeof(text), free_kb);
    append_str(text, &pos, sizeof(text), " kB\nCached:         ");
    append_uint(text, &pos, sizeof(text), (bcache_reclaimable() + pagecache_reclaimable()) * 4U);
    append_str(text, &pos, sizeof(text), " kB\nFramesTotal:    ");
    append_uint(text, &pos, sizeof(text), total_frames);
    append_str(text, &pos, sizeof(text), "\nFramesFree:     ");
    append_uint(text, &pos, sizeof(text), free_frames);
    append_str(text, &pos, sizeof(text), "\nOpenFiles:      ");
    append_int(text, &pos, sizeof(text), vfs_get_active_open_files());
    append_str(text, &pos, sizeof(text), "\nActiveVnodes:   ");
    append_int(text, &pos, sizeof(text), vfs_get_active_vnodes());
    append_str(text, &pos, sizeof(text), "\nActivePipes:    ");
    append_int(text, &pos, sizeof(text), pipe_get_active_count());
    append_str(text, &pos, sizeof(text), "\nEpollInstances: ");
    append_int(text, &pos, sizeof(text), epoll_get_active_instances());
    append_str(text, &pos, sizeof(text), "\nEpollItems:     ");
    append_int(text, &pos, sizeof(text), epoll_get_active_items());
    append_str(text, &pos, sizeof(text), "\nEventFds:       ");
    append_int(text, &pos, sizeof(text), eventfd_get_active_count());
    append_str(text, &pos, sizeof(text), "\nTimerFds:       ");
    append_int(text, &pos, sizeof(text), timerfd_get_active_count());
    append_str(text, &pos, sizeof(text), "\nTimerFdsArmed:  ");
    append_int(text, &pos, sizeof(text), timerfd_get_armed_count());
    append_str(text, &pos, sizeof(text), "\nSignalFds:      ");
    append_int(text, &pos, sizeof(text), signalfd_get_active_count());
    append_str(text, &pos, sizeof(text), "\nFlocks:         ");
    append_int(text, &pos, sizeof(text), flock_get_active_count());
    append_str(text, &pos, sizeof(text), "\nSleepTimers:    ");
    append_int(text, &pos, sizeof(text), timer_sleep_queue_count());
    append_str(text, &pos, sizeof(text), "\nFutexWaiters:   ");
    append_int(text, &pos, sizeof(text), futex_get_active_waiter_count());
    append_str(text, &pos, sizeof(text), "\nBcacheHits:     ");
    append_uint(text, &pos, sizeof(text), (uint32_t)bc_hits);
    append_str(text, &pos, sizeof(text), "\nBcacheMisses:   ");
    append_uint(text, &pos, sizeof(text), (uint32_t)bc_misses);
    append_str(text, &pos, sizeof(text), "\nBcacheEvictions:");
    append_uint(text, &pos, sizeof(text), (uint32_t)bc_evict);
    append_str(text, &pos, sizeof(text), "\nBcacheBypass:   ");
    append_uint(text, &pos, sizeof(text), (uint32_t)bc_bypass);
    append_str(text, &pos, sizeof(text), "\n");

    return procfs_read_helper(text, pos, offset, buf, count);
}

/* /proc/uptime */
static int proc_uptime_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[64];
    int pos = 0;
    uint32_t ticks = timer_get_ticks();
    uint32_t idle_ticks = timer_get_idle_ticks();

    append_uint(text, &pos, sizeof(text), ticks / 100);
    append_char(text, &pos, sizeof(text), '.');
    append_uint_pad2(text, &pos, sizeof(text), ticks % 100);
    append_char(text, &pos, sizeof(text), ' ');
    append_uint(text, &pos, sizeof(text), idle_ticks / 100);
    append_char(text, &pos, sizeof(text), '.');
    append_uint_pad2(text, &pos, sizeof(text), idle_ticks % 100);
    append_char(text, &pos, sizeof(text), '\n');

    return procfs_read_helper(text, pos, offset, buf, count);
}

/* /proc/version */
#ifndef MYOS_COMPILER_NAME
#define MYOS_COMPILER_NAME "x86_64-elf-gcc"
#endif
static int proc_version_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[160];
    int len = ksnprintf(text, sizeof(text),
        "MyOS version 6.1.0-myos (" MYOS_COMPILER_NAME " " __VERSION__ ") #1 UP PREEMPT " __DATE__ " " __TIME__ " x86_64 (Linux-compat ABI)\n");
    return procfs_read_helper(text, len, offset, buf, count);
}

/* /proc/stat (single-CPU UP accounting) */
static int proc_stat_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[512];
    int pos = 0;
    uint32_t ticks = timer_get_ticks();
    uint32_t idle = timer_get_idle_ticks();
    uint32_t busy = (ticks > idle) ? (ticks - idle) : 0;
    uint32_t user_ticks = busy / 2;
    uint32_t sys_ticks = busy - user_ticks;
    uint32_t running = 0, blocked = 0;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (!p || p->state == PROC_UNUSED) continue;
        if (p->state == PROC_READY) running++;
        else if (p->state == PROC_WAITING) blocked++;
    }
    pos = ksnprintf(text, sizeof(text),
        "cpu  %u 0 %u %u 0 0 0 0 0 0\n"
        "cpu0 %u 0 %u %u 0 0 0 0 0 0\n"
        "ctxt %u\n"
        "processes %u\n"
        "procs_running %u\n"
        "procs_blocked %u\n",
        user_ticks, sys_ticks, idle,
        user_ticks, sys_ticks, idle,
        ticks, (uint32_t)running + blocked, running, blocked);
    return procfs_read_helper(text, pos, offset, buf, count);
}

static inline void proc_cpuid(uint32_t code, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __asm__ volatile (
        "cpuid"
        : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
        : "a"(code)
    );
}

/* /proc/cpuinfo */
static int proc_cpuinfo_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[512];
    int pos = 0;

    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    char vendor[13] = {0};
    proc_cpuid(0, &eax, &ebx, &ecx, &edx);
    *(uint32_t*)&vendor[0] = ebx;
    *(uint32_t*)&vendor[4] = edx;
    *(uint32_t*)&vendor[8] = ecx;

    proc_cpuid(1, &eax, &ebx, &ecx, &edx);
    uint32_t stepping = eax & 0x0F;
    uint32_t model = (eax >> 4) & 0x0F;
    uint32_t family = (eax >> 8) & 0x0F;

    append_str(text, &pos, sizeof(text), "processor\t: 0\n");
    append_str(text, &pos, sizeof(text), "vendor_id\t: ");
    append_str(text, &pos, sizeof(text), vendor);
    append_str(text, &pos, sizeof(text), "\ncpu family\t: ");
    append_uint(text, &pos, sizeof(text), family);
    append_str(text, &pos, sizeof(text), "\nmodel\t\t: ");
    append_uint(text, &pos, sizeof(text), model);
    append_str(text, &pos, sizeof(text), "\nstepping\t: ");
    append_uint(text, &pos, sizeof(text), stepping);
    append_str(text, &pos, sizeof(text), "\ncpu cores\t: 1\nsiblings\t: 1\napicid\t\t: 0");
    append_str(text, &pos, sizeof(text), "\nflags\t\t: fpu vme de pse tsc msr pae mce cx8 apic sep mtrr pge mca cmov pat pse36 mmx fxsr sse sse2 lm nx");

    uint32_t max_leaf = 0;
    proc_cpuid(0, &max_leaf, &ebx, &ecx, &edx);
    if (max_leaf >= 7) {
        asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
        if (ebx & (1U << 7)) append_str(text, &pos, sizeof(text), " smep");
        if (ebx & (1U << 20)) append_str(text, &pos, sizeof(text), " smap");
    }
    append_str(text, &pos, sizeof(text), "\n");

    return procfs_read_helper(text, pos, offset, buf, count);
}

/*
 * Another process can end, or change its memory and files, whenever the timer interrupts us.
 * What these two return may be used only until interrupts are on again.
 */
static vma_t* areas_of(process_t* p) {
    if (!p->group || p->exiting || p->state == PROC_UNUSED || p->state == PROC_EXITED || p->state == PROC_ZOMBIE) return 0;
    return p->group->vma_list;
}

static open_file_t* file_of(process_t* p, int fd) {
    if (!p || !p->group || p->exiting || p->state == PROC_UNUSED || p->state == PROC_EXITED || p->state == PROC_ZOMBIE) return 0;
    open_file_t* of = fd >= 0 && fd < MAX_FDS ? p->group->fds[fd] : 0;
    return of && of->refcount > 0 ? of : 0;
}

/* /proc/<pid>/status */
static int proc_status_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!p || p->state == PROC_UNUSED) return -ENOENT;

    char text[512];
    int pos = 0;

    const char* state_str = "R (running)";
    if (p->state == PROC_READY) {
        state_str = "R (ready)";
    } else if (p->state == PROC_WAITING) {
        if (p->is_stopped) state_str = "T (stopped)";
        else state_str = "S (sleeping)";
    } else if (p->state == PROC_ZOMBIE) {
        state_str = "Z (zombie)";
    }

    uint32_t vm_pages = 0;
    int fds_count = 0;
    uint64_t irq = irq_save();
    for (vma_t* v = areas_of(p); v; v = v->next) vm_pages += (v->end - v->start) / 4096;
    for (int i = 0; i < MAX_FDS; i++) {
        if (file_of(p, i)) fds_count++;
    }
    int threads = p->group ? p->group->num_threads : 1;
    irq_restore(irq);

    append_str(text, &pos, sizeof(text), "Name:\t");
    append_str(text, &pos, sizeof(text), p->name);
    append_str(text, &pos, sizeof(text), "\nState:\t");
    append_str(text, &pos, sizeof(text), state_str);
    append_str(text, &pos, sizeof(text), "\nTgid:\t");
    append_int(text, &pos, sizeof(text), p->pid);
    append_str(text, &pos, sizeof(text), "\nPid:\t");
    append_int(text, &pos, sizeof(text), p->tid);
    append_str(text, &pos, sizeof(text), "\nThreads:\t");
    append_int(text, &pos, sizeof(text), threads);
    append_str(text, &pos, sizeof(text), "\nPPid:\t");
    append_int(text, &pos, sizeof(text), p->ppid);
    append_str(text, &pos, sizeof(text), "\nPgid:\t");
    append_int(text, &pos, sizeof(text), p->pgid);
    append_str(text, &pos, sizeof(text), "\nSid:\t");
    append_int(text, &pos, sizeof(text), p->sid);
    append_str(text, &pos, sizeof(text), "\nTicks:\t");
    append_uint(text, &pos, sizeof(text), p->cpu_ticks);
    append_str(text, &pos, sizeof(text), "\nVmPages:\t");
    append_uint(text, &pos, sizeof(text), vm_pages);
    append_str(text, &pos, sizeof(text), "\nFDSize:\t");
    append_int(text, &pos, sizeof(text), fds_count);
    append_str(text, &pos, sizeof(text), "\nkstack_hwm:\t");
    append_uint(text, &pos, sizeof(text), (uint32_t)kstack_get_hwm(p));
    append_str(text, &pos, sizeof(text), "\n");

    return procfs_read_helper(text, pos, offset, buf, count);
}

/* /proc/<pid>/cmdline */
static int proc_cmdline_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!p || p->state == PROC_UNUSED) return -ENOENT;

    char text[64];
    int pos = 0;
    append_str(text, &pos, sizeof(text), p->name);
    append_char(text, &pos, sizeof(text), '\n');

    return procfs_read_helper(text, pos, offset, buf, count);
}

/* /proc/cmdline */
static int proc_global_cmdline_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    extern const char* kernel_get_cmdline(void);
    const char* s = kernel_get_cmdline();
    if (!s) s = "mode=text\n";
    int len = 0;
    while (s[len]) len++;
    return procfs_read_helper(s, len, offset, buf, count);
}

/* Common stat for regular files in procfs */
static int procfs_file_stat(vnode_t* vn, struct stat* st) {
    st->st_dev = 0;
    st->st_ino = (uint32_t)(uintptr_t) vn;
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = 0;
    st->st_blksize = 512;
    st->st_blocks = 0;
    st->st_mtime = rtc_get_epoch();
    st->st_ctime = st->st_mtime;
    st->st_atime = st->st_mtime;
    return 0;
}

static const struct fs_ops global_cmdline_ops = {
    .read = proc_global_cmdline_read,
    .stat = procfs_file_stat
};

/* Common stat for directories in procfs */
static int procfs_dir_stat(vnode_t* vn, struct stat* st) {
    st->st_dev = 0;
    st->st_ino = (uint32_t)(uintptr_t) vn;
    st->st_mode = S_IFDIR | 0555;
    st->st_nlink = 2;
    st->st_size = 0;
    st->st_blksize = 512;
    st->st_blocks = 0;
    st->st_mtime = rtc_get_epoch();
    st->st_ctime = st->st_mtime;
    st->st_atime = st->st_mtime;
    return 0;
}

static int proc_kmutex_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    static char text[2048];
    int pos = kmutex_format_stats(text, sizeof(text));
    return procfs_read_helper(text, pos, offset, buf, count);
}

static const struct fs_ops kmutex_proc_ops = {
    .read = proc_kmutex_read,
    .stat = procfs_file_stat
};

static int proc_stress_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    static char text[1024];
    int pos = stress_format_stats(text, sizeof(text));
    return procfs_read_helper(text, pos, offset, buf, count);
}

static const struct fs_ops stress_proc_ops = {
    .read = proc_stress_read,
    .stat = procfs_file_stat
};

static const struct fs_ops meminfo_ops = {
    .read = proc_meminfo_read,
    .stat = procfs_file_stat
};

static const struct fs_ops uptime_ops = {
    .read = proc_uptime_read,
    .stat = procfs_file_stat
};

static const struct fs_ops version_ops = {
    .read = proc_version_read,
    .stat = procfs_file_stat
};

static const struct fs_ops stat_ops = {
    .read = proc_stat_read,
    .stat = procfs_file_stat
};

static int proc_mounts_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(1024);
    if (!text) return -ENOMEM;
    int pos = 0;

    for (int i = 0; i < 16; i++) {
        char dev[32];
        char path[64];
        char fstype[16];
        if (vfs_get_mount_info(i, dev, path, fstype)) {
            append_str(text, &pos, 1024, dev);
            append_char(text, &pos, 1024, ' ');
            append_str(text, &pos, 1024, path);
            append_char(text, &pos, 1024, ' ');
            append_str(text, &pos, 1024, fstype);
            append_str(text, &pos, 1024, vfs_mount_is_read_only(i) ? " ro,relatime 0 0\n" : " rw,relatime 0 0\n");
        }
    }

    int res = procfs_read_helper(text, pos, offset, buf, count);
    kfree(text);
    return res;
}

static int proc_partitions_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(4096);
    if (!text) return -ENOMEM;
    int pos = 0;
    append_str(text, &pos, 4096, "major minor  #blocks  name\n\n");
    char name[16];
    uint64_t sectors;
    for (int i = 0; block_info(i, name, &sectors) == 0; i++) {
        append_str(text, &pos, 4096, " 259 ");
        append_uint(text, &pos, 4096, (uint32_t) i);
        append_str(text, &pos, 4096, " ");
        append_uint(text, &pos, 4096, (uint32_t) (sectors / 2));
        append_str(text, &pos, 4096, " ");
        append_str(text, &pos, 4096, name);
        append_str(text, &pos, 4096, "\n");
    }
    int res = procfs_read_helper(text, pos, offset, buf, count);
    kfree(text);
    return res;
}

static int proc_filesystems_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[512];
    int pos = 0;
    append_str(text, &pos, sizeof(text), "nodev\tdevfs\nnodev\tprocfs\nnodev\ttmpfs\n");
    filesystem_t* f;
    for (int i = 0; (f = filesystem_at(i)) != 0; i++) {
        append_str(text, &pos, sizeof(text), f->needs_device ? "\t" : "nodev\t");
        append_str(text, &pos, sizeof(text), f->name);
        append_str(text, &pos, sizeof(text), "\n");
    }
    return procfs_read_helper(text, pos, offset, buf, count);
}

static const struct fs_ops partitions_ops = { .read = proc_partitions_read, .stat = procfs_file_stat };
static const struct fs_ops filesystems_ops = { .read = proc_filesystems_read, .stat = procfs_file_stat };

static const struct fs_ops cpuinfo_ops = {
    .read = proc_cpuinfo_read,
    .stat = procfs_file_stat
};

static const struct fs_ops mounts_ops = {
    .read = proc_mounts_read,
    .stat = procfs_file_stat
};

static const struct fs_ops status_ops = {
    .read = proc_status_read,
    .stat = procfs_file_stat
};

static const struct fs_ops cmdline_ops = {
    .read = proc_cmdline_read,
    .stat = procfs_file_stat
};

static void append_hex64(char* buf, int* pos, int max, uint64_t val, int width) {
    char tmp[16];
    const char hex_chars[] = "0123456789abcdef";
    for (int i = width - 1; i >= 0; i--) {
        tmp[i] = hex_chars[val & 0xF];
        val >>= 4;
    }
    for (int i = 0; i < width; i++) {
        append_char(buf, pos, max, tmp[i]);
    }
}

/* /proc/<pid>/exe */
static int proc_exe_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!p || p->state == PROC_UNUSED) return -ENOENT;

    char text[280];
    int pos = 0;
    const char* ex = p->exe_path[0] ? p->exe_path : "/bin/sh";
    append_str(text, &pos, sizeof(text), ex);
    append_char(text, &pos, sizeof(text), '\n');
    return procfs_read_helper(text, pos, offset, buf, count);
}

static int proc_exe_stat(vnode_t* vn, struct stat* st) {
    int slot = (int)(uintptr_t)vn->fs_data;
    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!p || p->state == PROC_UNUSED) return -ENOENT;

    const char* ex = p->exe_path[0] ? p->exe_path : "/bin/sh";
    uint32_t slen = 0;
    while (ex[slen]) slen++;

    st->st_dev = 0;
    st->st_ino = (uint32_t)(uintptr_t)vn;
    st->st_mode = S_IFLNK | 0777;
    st->st_nlink = 1;
    st->st_size = slen;
    st->st_blksize = 512;
    st->st_blocks = 1;
    st->st_mtime = rtc_get_epoch();
    st->st_ctime = st->st_mtime;
    st->st_atime = st->st_mtime;
    return 0;
}

static const struct fs_ops exe_ops = {
    .read = proc_exe_read,
    .stat = proc_exe_stat
};

/* /proc/<pid>/maps */
static int proc_maps_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!p || p->state == PROC_UNUSED) return -ENOENT;

    char* text = (char*) kmalloc(2048);
    if (!text) return -ENOMEM;
    int pos = 0;
    uint64_t irq = irq_save();
    vma_t* v = areas_of(p);
    while (v && pos < 2048 - 128) {
        append_hex64(text, &pos, 2048, v->start, 12);
        append_char(text, &pos, 2048, '-');
        append_hex64(text, &pos, 2048, v->end, 12);
        append_char(text, &pos, 2048, ' ');
        append_char(text, &pos, 2048, (v->prot & VMA_PROT_READ) ? 'r' : '-');
        append_char(text, &pos, 2048, (v->prot & VMA_PROT_WRITE) ? 'w' : '-');
        append_char(text, &pos, 2048, (v->prot & VMA_PROT_EXEC) ? 'x' : '-');
        append_char(text, &pos, 2048, (v->flags & VMA_FLAG_SHARED) ? 's' : 'p');
        append_char(text, &pos, 2048, ' ');
        append_hex64(text, &pos, 2048, v->offset, 8);
        append_str(text, &pos, 2048, " 00:00 0 ");
        if (v->flags & VMA_FLAG_HEAP) {
            append_str(text, &pos, 2048, "                 [heap]");
        } else if (v->flags & VMA_FLAG_STACK) {
            append_str(text, &pos, 2048, "                 [stack]");
        } else if (v->flags & VMA_FLAG_VDSO) {
            append_str(text, &pos, 2048, v->offset ? "                 [vdso]" : "                 [vvar]");
        } else if (v->flags & VMA_FLAG_FILE) {
            append_str(text, &pos, 2048, "                 ");
            append_str(text, &pos, 2048, p->exe_path[0] ? p->exe_path : p->name);
        }
        append_char(text, &pos, 2048, '\n');
        v = v->next;
    }
    irq_restore(irq);

    int res = procfs_read_helper(text, pos, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops maps_ops = {
    .read = proc_maps_read,
    .stat = procfs_file_stat
};

/* /proc/net and /proc/net/unix operations */
static int net_unix_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(2048);
    if (!text) return -ENOMEM;
    int pos = 0;

    append_str(text, &pos, 2048, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    socket_t* s = socket_get_list_head();
    while (s && pos < 2048 - 128) {
        append_hex(text, &pos, 2048, (uint32_t)(uintptr_t)s, 8);
        append_str(text, &pos, 2048, ": ");
        append_hex(text, &pos, 2048, (uint32_t)s->refcount, 8);
        append_char(text, &pos, 2048, ' ');
        append_hex(text, &pos, 2048, (uint32_t)s->protocol, 8);
        append_char(text, &pos, 2048, ' ');
        append_hex(text, &pos, 2048, (uint32_t)s->flags, 8);
        append_char(text, &pos, 2048, ' ');
        append_hex(text, &pos, 2048, (uint32_t)s->type, 4);
        append_char(text, &pos, 2048, ' ');
        append_hex(text, &pos, 2048, (uint32_t)s->state, 2);
        append_char(text, &pos, 2048, ' ');
        append_uint(text, &pos, 2048, s->inode);
        append_char(text, &pos, 2048, ' ');
        if (s->sun_path[0]) {
            append_str(text, &pos, 2048, s->sun_path);
        } else if (s->peer_path[0]) {
            append_str(text, &pos, 2048, s->peer_path);
        }
        append_char(text, &pos, 2048, '\n');
        s = s->next_all;
    }

    int res = procfs_read_helper(text, pos, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops net_unix_ops = {
    .read = net_unix_read,
    .stat = procfs_file_stat
};

static int net_dev_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(2048);
    if (!text) return -ENOMEM;
    int pos = 0;
    append_str(text, &pos, 2048,
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
    for (netdev_t* d = netdev_get_list(); d && pos < 2048 - 160; d = d->next) {
        char line[160];
        ksnprintf(line, sizeof(line),
            "%6s: %8u %8u %4u %4u    0     0          0         0 %8u %8u %4u %4u    0     0       0          0\n",
            d->name, d->rx_bytes, d->rx_packets, d->rx_errors, d->rx_dropped,
            d->tx_bytes, d->tx_packets, d->tx_errors, d->tx_dropped);
        append_str(text, &pos, 2048, line);
    }
    int res = procfs_read_helper(text, pos, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops net_dev_ops = {
    .read = net_dev_read,
    .stat = procfs_file_stat
};

static int net_tcp_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(4096);
    if (!text) return -ENOMEM;
    int len = tcp_get_table_text(text, 4096);
    int res = procfs_read_helper(text, len, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops net_tcp_ops = {
    .read = net_tcp_read,
    .stat = procfs_file_stat
};

static int net_udp_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(4096);
    if (!text) return -ENOMEM;
    int len = udp_get_table_text(text, 4096);
    int res = procfs_read_helper(text, len, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops net_udp_ops = {
    .read = net_udp_read,
    .stat = procfs_file_stat
};

static int net_arp_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(2048);
    if (!text) return -ENOMEM;
    int len = arp_get_table_text(text, 2048);
    int res = procfs_read_helper(text, len, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops net_arp_ops = {
    .read = net_arp_read,
    .stat = procfs_file_stat
};

static int net_route_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(2048);
    if (!text) return -ENOMEM;
    int len = route_get_table_text(text, 2048);
    int res = procfs_read_helper(text, len, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops net_route_ops = {
    .read = net_route_read,
    .stat = procfs_file_stat
};

static int proc_pci_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char* text = (char*) kmalloc(2048);
    if (!text) return -ENOMEM;
    int pos = 0;
    int cnt = pci_device_count();
    for (int i = 0; i < cnt && pos < 2048 - 128; i++) {
        const pci_device_t* dev = pci_get_device(i);
        if (!dev) continue;
        char line[128];
        ksnprintf(line, sizeof(line),
            "PCI: %02x:%02x.%x %04x:%04x class=%02x%02x irq=%u bar0=0x%x\n",
            dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id,
            dev->class_code, dev->subclass, dev->irq_line, dev->bars[0]);
        append_str(text, &pos, 2048, line);
    }
    int res = procfs_read_helper(text, pos, offset, buf, count);
    kfree(text);
    return res;
}

static const struct fs_ops proc_pci_ops = {
    .read = proc_pci_read,
    .stat = procfs_file_stat
};

static int net_killswitch_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    char text[8];
    int len = ksnprintf(text, sizeof(text), "%d\n", net_killswitch_active());
    return procfs_read_helper(text, len, offset, buf, count);
}

static int net_killswitch_write(vnode_t* vn, uint64_t offset, const uint8_t* buf, uint32_t count) {
    (void) vn; (void) offset;
    process_t* me = scheduler_current();
    if (me && me->agent_id != 0) {
        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "write /proc/sys/net/killswitch denied for agent");
        return -EPERM;
    }
    if (count > 0) {
        if (buf[0] == '1') {
            net_killswitch_set(1);
            agent_audit_log(0, AUDIT_EVENT_KILLSWITCH, "net-killswitch-active");
        } else if (buf[0] == '0') {
            net_killswitch_set(0);
            agent_audit_log(0, AUDIT_EVENT_KILLSWITCH, "net-killswitch-restored");
        }
    }
    return count;
}

static const struct fs_ops net_killswitch_ops = {
    .read = net_killswitch_read,
    .write = net_killswitch_write,
    .stat = procfs_file_stat
};

/* "eth0 52:54:00:12:34:56 10.0.2.15 255.255.255.0 10.0.2.2 10.0.2.3": card, address, mask, gateway, DNS server */
static int net_address_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    (void) vn;
    netdev_t* d = netdev_get_default();
    if (d->flags & NETDEV_FLAG_LOOPBACK) return 0; /* no card */
    char text[128];
    const uint32_t a[4] = { d->ip, d->netmask, d->gateway, d->dns };
    int len = ksnprintf(text, sizeof(text), "%s %02x:%02x:%02x:%02x:%02x:%02x", d->name,
                        d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5]);
    for (int i = 0; i < 4; i++) {
        const uint8_t* b = (const uint8_t*) &a[i];
        len += ksnprintf(text + len, sizeof(text) - (size_t) len, " %u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    }
    len += ksnprintf(text + len, sizeof(text) - (size_t) len, "\n");
    return procfs_read_helper(text, len, offset, buf, count);
}

/* Takes address, mask, gateway and DNS server in one write; 0.0.0.0 means that there is none of the last two */
static int net_address_write(vnode_t* vn, uint64_t offset, const uint8_t* buf, uint32_t count) {
    (void) vn; (void) offset;
    process_t* me = scheduler_current();
    if (me && me->agent_id != 0) {
        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "write /proc/sys/net/address denied for agent");
        return -EPERM;
    }
    char text[80];
    if (count == 0 || count >= sizeof(text)) return -EINVAL;
    memcpy(text, buf, count);
    text[count] = '\0';
    uint32_t a[4] = {0};
    const char* p = text;
    for (int i = 0; i < 16; i++) {
        uint32_t v = 0;
        int digits = 0;
        for (; *p >= '0' && *p <= '9' && digits < 3; p++, digits++) v = v * 10 + (uint32_t) (*p - '0');
        if (digits == 0 || v > 255) return -EINVAL;
        ((uint8_t*) a)[i] = (uint8_t) v;
        if (i < 15 && *p++ != (i % 4 == 3 ? ' ' : '.')) return -EINVAL;
    }
    if (*p == '\n') p++;
    if (*p) return -EINVAL;
    int rc = netdev_configure(a[0], a[1], a[2], a[3]);
    return rc < 0 ? rc : (int) count;
}

static const struct fs_ops net_address_ops = {
    .read = net_address_read,
    .write = net_address_write,
    .stat = procfs_file_stat
};

static vnode_t proc_sys_net_address_vnode = { .type = VNODE_FILE, .ops = &net_address_ops, .refcount = 1000 };

static vnode_t proc_sys_dir_vnode;
static vnode_t proc_sys_net_dir_vnode;
static vnode_t proc_sys_net_killswitch_vnode;

static int proc_sys_net_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    (void) dir;
    if (streq(name, ".")) {
        *out = &proc_sys_net_dir_vnode;
        vnode_ref(&proc_sys_net_dir_vnode);
        return 0;
    }
    if (streq(name, "..")) {
        *out = &proc_sys_dir_vnode;
        vnode_ref(&proc_sys_dir_vnode);
        return 0;
    }
    if (streq(name, "address")) {
        *out = &proc_sys_net_address_vnode;
        vnode_ref(&proc_sys_net_address_vnode);
        return 0;
    }
    if (streq(name, "killswitch")) {
        *out = &proc_sys_net_killswitch_vnode;
        vnode_ref(&proc_sys_net_killswitch_vnode);
        return 0;
    }
    return -ENOENT;
}

static int proc_sys_net_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 310; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "killswitch");
        return 1;
    }
    if (index == 3) {
        entry->d_ino = 311; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "address");
        return 1;
    }
    return 0;
}

static const struct fs_ops proc_sys_net_dir_ops = {
    .lookup = proc_sys_net_dir_lookup,
    .readdir = proc_sys_net_dir_readdir,
    .stat = procfs_dir_stat
};

static int proc_sys_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    (void) dir;
    if (streq(name, ".")) {
        *out = &proc_sys_dir_vnode;
        vnode_ref(&proc_sys_dir_vnode);
        return 0;
    }
    if (streq(name, "..")) {
        *out = &proc_root_vnode;
        vnode_ref(&proc_root_vnode);
        return 0;
    }
    if (streq(name, "net")) {
        *out = &proc_sys_net_dir_vnode;
        vnode_ref(&proc_sys_net_dir_vnode);
        return 0;
    }
    return -ENOENT;
}

static int proc_sys_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 309; entry->d_type = 2; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "net");
        return 1;
    }
    return 0;
}

static const struct fs_ops proc_sys_dir_ops = {
    .lookup = proc_sys_dir_lookup,
    .readdir = proc_sys_dir_readdir,
    .stat = procfs_dir_stat
};

static int proc_net_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    (void) dir;
    if (streq(name, ".")) {
        *out = &proc_net_dir_vnode;
        vnode_ref(&proc_net_dir_vnode);
        return 0;
    }
    if (streq(name, "..")) {
        *out = &proc_root_vnode;
        vnode_ref(&proc_root_vnode);
        return 0;
    }
    if (streq(name, "unix")) {
        *out = &proc_net_unix_vnode;
        vnode_ref(&proc_net_unix_vnode);
        return 0;
    }
    if (streq(name, "dev")) {
        *out = &proc_net_dev_vnode;
        vnode_ref(&proc_net_dev_vnode);
        return 0;
    }
    if (streq(name, "tcp")) {
        *out = &proc_net_tcp_vnode;
        vnode_ref(&proc_net_tcp_vnode);
        return 0;
    }
    if (streq(name, "udp")) {
        *out = &proc_net_udp_vnode;
        vnode_ref(&proc_net_udp_vnode);
        return 0;
    }
    if (streq(name, "arp")) {
        *out = &proc_net_arp_vnode;
        vnode_ref(&proc_net_arp_vnode);
        return 0;
    }
    if (streq(name, "route")) {
        *out = &proc_net_route_vnode;
        vnode_ref(&proc_net_route_vnode);
        return 0;
    }
    if (streq(name, "killswitch")) {
        *out = &proc_sys_net_killswitch_vnode;
        vnode_ref(&proc_sys_net_killswitch_vnode);
        return 0;
    }
    return -ENOENT;
}

static int proc_net_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 300; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "unix");
        return 1;
    }
    if (index == 3) {
        entry->d_ino = 301; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "dev");
        return 1;
    }
    if (index == 4) {
        entry->d_ino = 302; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "tcp");
        return 1;
    }
    if (index == 5) {
        entry->d_ino = 303; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "udp");
        return 1;
    }
    if (index == 6) {
        entry->d_ino = 304; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "arp");
        return 1;
    }
    if (index == 7) {
        entry->d_ino = 305; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "route");
        return 1;
    }
    if (index == 8) {
        entry->d_ino = 306; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "killswitch");
        return 1;
    }
    return 0;
}

static const struct fs_ops proc_net_dir_ops = {
    .lookup = proc_net_dir_lookup,
    .readdir = proc_net_dir_readdir,
    .stat = procfs_dir_stat
};

/* /proc/<pid>/fd operations */
static int proc_fd_entry_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    uint32_t val = (uint32_t)(uintptr_t) vn->fs_data;
    int slot = (int)(int16_t)(val >> 16);
    int fd = (int)(int16_t)(val & 0xFFFF);

    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    char text[300]; /* a path has up to 255 */
    int pos = 0;
    uint64_t irq = irq_save();
    open_file_t* of = file_of(p, fd);
    if (!of) {
        irq_restore(irq);
        return -EBADF;
    }

    if (of->type == OPEN_FILE_SOCKET && of->sock) {
        socket_t* s = (socket_t*) of->sock;
        append_str(text, &pos, sizeof(text), "socket:[");
        append_uint(text, &pos, sizeof(text), s->inode);
        append_str(text, &pos, sizeof(text), "]\n");
    } else if (of->type == OPEN_FILE_PIPE && of->pipe) {
        append_str(text, &pos, sizeof(text), "pipe:[");
        append_uint(text, &pos, sizeof(text), (uint32_t)(uintptr_t)of->pipe);
        append_str(text, &pos, sizeof(text), "]\n");
    } else if (of->type == OPEN_FILE_CONSOLE) {
        append_str(text, &pos, sizeof(text), "/dev/console\n");
    } else if (of->type == OPEN_FILE_VNODE && of->vnode) {
        if (of->path[0]) {
            append_str(text, &pos, sizeof(text), of->path);
            append_char(text, &pos, sizeof(text), '\n');
        } else {
            append_str(text, &pos, sizeof(text), "vnode\n");
        }
    } else {
        append_str(text, &pos, sizeof(text), "unknown\n");
    }
    irq_restore(irq);

    return procfs_read_helper(text, pos, offset, buf, count);
}

static int proc_fd_entry_stat(vnode_t* vn, struct stat* st) {
    uint32_t val = (uint32_t)(uintptr_t) vn->fs_data;
    int slot = (int)(int16_t)(val >> 16);
    int fd = (int)(int16_t)(val & 0xFFFF);

    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!file_of(p, fd)) return -EBADF;

    st->st_dev = 0;
    st->st_ino = 3000 + fd;
    st->st_mode = S_IFLNK | 0777;
    st->st_nlink = 1;
    st->st_size = 64;
    st->st_blksize = 512;
    st->st_blocks = 1;
    st->st_atime = 0;
    st->st_mtime = 0;
    st->st_ctime = 0;
    return 0;
}

static const struct fs_ops proc_fd_entry_ops = {
    .read = proc_fd_entry_read,
    .stat = proc_fd_entry_stat
};

static int proc_fd_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    int slot = (int)(uintptr_t)dir->fs_data;
    if (streq(name, ".")) {
        *out = dir;
        vnode_ref(dir);
        return 0;
    }
    if (streq(name, "..")) {
        vnode_t* parent = (slot < 0) ? &proc_self_dir_vnode : &proc_dir_vnodes[slot];
        *out = parent;
        vnode_ref(parent);
        return 0;
    }
    if (is_all_digits(name)) {
        int fd = parse_int(name);
        process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
        if (file_of(p, fd)) {
            uint32_t data = ((uint32_t)(int16_t)slot << 16) | (uint32_t)(uint16_t)fd;
            vnode_t* vn = vnode_alloc(VNODE_FILE, &proc_fd_entry_ops, (void*)(uintptr_t)data);
            if (!vn) return -ENOMEM;
            vn->parent = dir;
            vnode_ref(dir);
            *out = vn;
            return 0;
        }
    }
    return -ENOENT;
}

static int proc_fd_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    int slot = (int)(uintptr_t)dir->fs_data;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }

    process_t* p = (slot < 0) ? scheduler_current() : process_table_entry(slot);
    if (!p) return 0;

    int start_fd = (int)(index - 2);
    for (int i = start_fd; i < MAX_FDS; i++) {
        if (file_of(p, i)) {
            entry->d_ino = 2000 + i;
            entry->d_type = 1;
            entry->d_size = 0;
            int pos = 0;
            append_uint(entry->d_name, &pos, sizeof(entry->d_name), (uint32_t)i);
            /* Advance offset directly to slot i + 1 so closing lower fds mid-scan never skips entries. */
            return (i - start_fd) + 1;
        }
    }
    return 0;
}

static const struct fs_ops proc_fd_dir_ops = {
    .lookup = proc_fd_dir_lookup,
    .readdir = proc_fd_dir_readdir,
    .stat = procfs_dir_stat
};

/* /proc/<pid> operations */
static int proc_pid_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    int slot = (int)(uintptr_t)dir->fs_data;
    if (slot >= 0) {
        process_t* me = scheduler_current();
        process_t* p = process_table_entry(slot);
        if (!p || p->state == PROC_UNUSED || p->state == PROC_EXITED) return -ENOENT;
        if (me && me->agent_id > 0 && p->agent_id != me->agent_id) return -ENOENT;
    }
    if (streq(name, ".")) {
        *out = dir;
        vnode_ref(dir);
        return 0;
    }
    if (streq(name, "..")) {
        *out = &proc_root_vnode;
        vnode_ref(&proc_root_vnode);
        return 0;
    }
    if (streq(name, "mem")) {
        return -ENOENT; /* Security: no /proc/<pid>/mem at all */
    }
    if (streq(name, "status")) {
        vnode_t* target = (slot < 0) ? &proc_self_status_vnode : &proc_status_vnodes[slot];
        *out = target;
        vnode_ref(target);
        return 0;
    }
    if (streq(name, "cmdline")) {
        vnode_t* target = (slot < 0) ? &proc_self_cmdline_vnode : &proc_cmdline_vnodes[slot];
        *out = target;
        vnode_ref(target);
        return 0;
    }
    if (streq(name, "exe")) {
        vnode_t* target = (slot < 0) ? &proc_self_exe_vnode : &proc_exe_vnodes[slot];
        *out = target;
        vnode_ref(target);
        return 0;
    }
    if (streq(name, "maps")) {
        vnode_t* target = (slot < 0) ? &proc_self_maps_vnode : &proc_maps_vnodes[slot];
        *out = target;
        vnode_ref(target);
        return 0;
    }
    if (streq(name, "fd")) {
        vnode_t* target = (slot < 0) ? &proc_self_fd_dir_vnode : &proc_fd_dir_vnodes[slot];
        *out = target;
        vnode_ref(target);
        return 0;
    }
    return -ENOENT;
}

static int proc_pid_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 3; entry->d_type = 1; entry->d_size = 0;
        append_str(entry->d_name, &(int){0}, sizeof(entry->d_name), "status");
        return 1;
    }
    if (index == 3) {
        entry->d_ino = 4; entry->d_type = 1; entry->d_size = 0;
        append_str(entry->d_name, &(int){0}, sizeof(entry->d_name), "cmdline");
        return 1;
    }
    if (index == 4) {
        entry->d_ino = 5; entry->d_type = 2; entry->d_size = 0;
        append_str(entry->d_name, &(int){0}, sizeof(entry->d_name), "fd");
        return 1;
    }
    if (index == 5) {
        entry->d_ino = 6; entry->d_type = 1; entry->d_size = 0;
        append_str(entry->d_name, &(int){0}, sizeof(entry->d_name), "exe");
        return 1;
    }
    if (index == 6) {
        entry->d_ino = 7; entry->d_type = 1; entry->d_size = 0;
        append_str(entry->d_name, &(int){0}, sizeof(entry->d_name), "maps");
        return 1;
    }
    return 0;
}

static const struct fs_ops proc_pid_dir_ops = {
    .lookup = proc_pid_dir_lookup,
    .readdir = proc_pid_dir_readdir,
    .stat = procfs_dir_stat
};

/* /proc/agents/log read */
static int proc_agents_log_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    return agent_audit_read((uint32_t)(uintptr_t) vn->fs_data, offset, buf, count);
}

static const struct fs_ops agents_log_ops = {
    .read = proc_agents_log_read,
    .stat = procfs_file_stat
};

static agent_info_t s_proc_agent_info;
static char s_proc_agent_text[2048];

/* /proc/agents/<id>/status read */
static int proc_agent_status_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    if (agent_get_info(slot + 1, &s_proc_agent_info) != 0) return -ENOENT;

    int pos = 0;
    const char* st_str = "UNUSED";
    if (s_proc_agent_info.state == AGENT_STATE_RUNNING) st_str = "RUNNING";
    else if (s_proc_agent_info.state == AGENT_STATE_SUSPENDED) st_str = "SUSPENDED";
    else if (s_proc_agent_info.state == AGENT_STATE_KILLED) st_str = "KILLED";

    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "Id:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), (uint32_t)s_proc_agent_info.id);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nName:\t");
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.name);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nPrincipal:\t");
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.principal);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nFlowTaint:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), flow_agent_labels(slot + 1));
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nState:\t");
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), st_str);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nOwnerPid:\t");
    append_int(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.owner_pid);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nParentId:\t");
    append_int(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.parent_agent_id);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nProcs:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.procs_count);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nCpuTicks:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.cpu_ticks);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMemPages:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.mem_pages);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nTokens:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.tokens_used);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nNetBytes:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.net_bytes_used);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\n");

    return procfs_read_helper(s_proc_agent_text, pos, offset, buf, count);
}

static const struct fs_ops agent_status_ops = {
    .read = proc_agent_status_read,
    .stat = procfs_file_stat
};

/* /proc/agents/<id>/caps read */
static int proc_agent_caps_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    if (agent_get_info(slot + 1, &s_proc_agent_info) != 0) return -ENOENT;

    int pos = 0;
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "Mask:\t0x");
    append_hex(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.mask, 8);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nFsRead:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_fs_read && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.fs_read[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nFsWrite:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_fs_write && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.fs_write[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nExec:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_exec && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.exec[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nConnect:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_connect && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.connect[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nBusCall:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_bus_call && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.bus_call[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nBusProvide:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_bus_provide && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.bus_provide[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nWindowObserve:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_window_observe && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.window_observe[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nWindowAct:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_window_act && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.window_act[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMemRead:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_mem_read && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.mem_read[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMemWrite:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_mem_write && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.mem_write[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nNetRawInet:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), (s_proc_agent_info.caps.mask & CAP_NET_RAW_INET) ? 1 : 0);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nNetHttp:\t");
    for (uint32_t i = 0; i < s_proc_agent_info.caps.num_net_http && i < MAX_PATH_RULES; i++) {
        if (i > 0) append_char(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), ',');
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.caps.net_http[i].prefix);
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nWindowSecret:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), (s_proc_agent_info.caps.mask & CAP_WINDOW_SECRET) ? 1 : 0);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nWindowRaw:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), (s_proc_agent_info.caps.mask & CAP_WINDOW_RAW) ? 1 : 0);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nModelBackends:\t");
    uint32_t mb = s_proc_agent_info.caps.model_backends;
    if (mb == 0 || mb == MODEL_BACKEND_ALL) {
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "local,host");
    } else if (mb == MODEL_BACKEND_LOCAL) {
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "local");
    } else if (mb == MODEL_BACKEND_HOST) {
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "host");
    } else {
        append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "none");
    }
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nSyscallProfile:\t");
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text),
               agent_sc_profile_name(s_proc_agent_info.caps.syscall_profile));
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\n");

    return procfs_read_helper(s_proc_agent_text, pos, offset, buf, count);
}

static const struct fs_ops agent_caps_ops = {
    .read = proc_agent_caps_read,
    .stat = procfs_file_stat
};

/* /proc/agents/<id>/budget read */
static int proc_agent_budget_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    int slot = (int)(uintptr_t)vn->fs_data;
    if (agent_get_info(slot + 1, &s_proc_agent_info) != 0) return -ENOENT;

    int pos = 0;
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "MaxCpuTicks:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.budget.max_cpu_ticks);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMaxMemPages:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.budget.max_mem_pages);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMaxProcs:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.budget.max_procs);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMaxTokens:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.budget.max_tokens);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nTokensUsed:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.tokens_used);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nMaxNetBytes:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.budget.max_net_bytes);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\nNetBytesUsed:\t");
    append_uint(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), s_proc_agent_info.usage.net_bytes_used);
    append_str(s_proc_agent_text, &pos, sizeof(s_proc_agent_text), "\n");

    return procfs_read_helper(s_proc_agent_text, pos, offset, buf, count);
}

static const struct fs_ops agent_budget_ops = {
    .read = proc_agent_budget_read,
    .stat = procfs_file_stat
};

/* /proc/agents/<id> directory ops */
static int proc_agent_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    int slot = (int)(uintptr_t)dir->fs_data;
    if (streq(name, ".")) {
        *out = dir;
        vnode_ref(dir);
        return 0;
    }
    if (streq(name, "..")) {
        *out = &proc_agents_dir_vnode;
        vnode_ref(&proc_agents_dir_vnode);
        return 0;
    }
    if (streq(name, "status")) {
        *out = &proc_agent_status_vnodes[slot];
        vnode_ref(&proc_agent_status_vnodes[slot]);
        return 0;
    }
    if (streq(name, "caps")) {
        *out = &proc_agent_caps_vnodes[slot];
        vnode_ref(&proc_agent_caps_vnodes[slot]);
        return 0;
    }
    if (streq(name, "budget")) {
        *out = &proc_agent_budget_vnodes[slot];
        vnode_ref(&proc_agent_budget_vnodes[slot]);
        return 0;
    }
    return -ENOENT;
}

static int proc_agent_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 3; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "status");
        return 1;
    }
    if (index == 3) {
        entry->d_ino = 4; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "caps");
        return 1;
    }
    if (index == 4) {
        entry->d_ino = 5; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "budget");
        return 1;
    }
    return 0;
}

static const struct fs_ops proc_agent_dir_ops = {
    .lookup = proc_agent_dir_lookup,
    .readdir = proc_agent_dir_readdir,
    .stat = procfs_dir_stat
};

/* /proc/agents directory ops */
static int proc_agents_dir_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    if (streq(name, ".")) {
        *out = dir;
        vnode_ref(dir);
        return 0;
    }
    if (streq(name, "..")) {
        *out = &proc_root_vnode;
        vnode_ref(&proc_root_vnode);
        return 0;
    }
    if (streq(name, "log")) {
        *out = vnode_alloc(VNODE_FILE, &agents_log_ops, (void*)(uintptr_t) agent_audit_first());
        if (!*out) return -ENFILE;
        return 0;
    }
    if (is_all_digits(name)) {
        int id = parse_int(name);
        agent_t* ag = agent_get_by_id(id);
        if (ag) {
            *out = &proc_agent_dir_vnodes[id - 1];
            vnode_ref(&proc_agent_dir_vnodes[id - 1]);
            return 0;
        }
    }
    return -ENOENT;
}

static int proc_agents_dir_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 3; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "log");
        return 1;
    }

    uint32_t target_idx = index - 3;
    uint32_t active_count = 0;
    for (int i = 1; i <= MAX_AGENTS; i++) {
        agent_t* ag = agent_get_by_id(i);
        if (ag) {
            if (active_count == target_idx) {
                entry->d_ino = 500 + i;
                entry->d_type = 2; /* directory */
                entry->d_size = 0;
                int pos = 0;
                append_uint(entry->d_name, &pos, sizeof(entry->d_name), (uint32_t)i);
                return 1;
            }
            active_count++;
        }
    }
    return 0;
}

static const struct fs_ops proc_agents_dir_ops = {
    .lookup = proc_agents_dir_lookup,
    .readdir = proc_agents_dir_readdir,
    .stat = procfs_dir_stat
};

/* /proc root directory operations */
static int proc_root_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    if (streq(name, ".") || streq(name, "..")) {
        *out = dir;
        vnode_ref(dir);
        return 0;
    }
    if (streq(name, "meminfo")) {
        *out = &proc_meminfo_vnode;
        vnode_ref(&proc_meminfo_vnode);
        return 0;
    }
    if (streq(name, "uptime")) {
        *out = &proc_uptime_vnode;
        vnode_ref(&proc_uptime_vnode);
        return 0;
    }
    if (streq(name, "version")) {
        *out = &proc_version_vnode;
        vnode_ref(&proc_version_vnode);
        return 0;
    }
    if (streq(name, "cpuinfo")) {
        *out = &proc_cpuinfo_vnode;
        vnode_ref(&proc_cpuinfo_vnode);
        return 0;
    }
    if (streq(name, "stat")) {
        *out = &proc_stat_vnode;
        vnode_ref(&proc_stat_vnode);
        return 0;
    }
    if (streq(name, "partitions") || streq(name, "filesystems")) {
        *out = name[0] == 'p' ? &proc_partitions_vnode : &proc_filesystems_vnode;
        vnode_ref(*out);
        return 0;
    }
    if (streq(name, "mounts")) {
        *out = &proc_mounts_vnode;
        vnode_ref(&proc_mounts_vnode);
        return 0;
    }
    if (streq(name, "net")) {
        *out = &proc_net_dir_vnode;
        vnode_ref(&proc_net_dir_vnode);
        return 0;
    }
    if (streq(name, "self")) {
        *out = &proc_self_dir_vnode;
        vnode_ref(&proc_self_dir_vnode);
        return 0;
    }
    if (streq(name, "cmdline")) {
        *out = &proc_global_cmdline_vnode;
        vnode_ref(&proc_global_cmdline_vnode);
        return 0;
    }
    if (streq(name, "agents")) {
        process_t* me = scheduler_current();
        if (me && me->agent_id > 0) return -ENOENT;
        *out = &proc_agents_dir_vnode;
        vnode_ref(&proc_agents_dir_vnode);
        return 0;
    }
    if (streq(name, "pci")) {
        *out = &proc_pci_vnode;
        vnode_ref(&proc_pci_vnode);
        return 0;
    }
#if CONFIG_TRACE
    if (trace_proc_lookup(name, out) == 0) return 0;
#endif
    if (streq(name, "kmutex")) {
        *out = &proc_kmutex_vnode;
        vnode_ref(&proc_kmutex_vnode);
        return 0;
    }
    if (streq(name, "stress")) {
        *out = &proc_stress_vnode;
        vnode_ref(&proc_stress_vnode);
        return 0;
    }
    if (streq(name, "sys")) {
        *out = &proc_sys_dir_vnode;
        vnode_ref(&proc_sys_dir_vnode);
        return 0;
    }
    if (is_all_digits(name)) {
        int pid = parse_int(name);
        process_t* me = scheduler_current();
        for (int i = 0; i < MAX_PROCESSES; i++) {
            process_t* p = process_table_entry(i);
            if (p && p->state != PROC_UNUSED && p->state != PROC_EXITED && p->pid == pid) {
#ifndef MYOS_MUTATE_PROCFS_VIS
                if (me && me->agent_id > 0 && p->agent_id != me->agent_id) {
                    agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "procfs_pid_lookup");
                    return -ENOENT; /* Sandboxed agent sees only its own processes */
                }
#endif
                *out = &proc_dir_vnodes[i];
                vnode_ref(&proc_dir_vnodes[i]);
                return 0;
            }
        }
    }
    return -ENOENT;
}

static int proc_root_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    (void) dir;
    process_t* me = scheduler_current();
    if (index == 0) {
        entry->d_ino = 1; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        return 1;
    }
    if (index == 1) {
        entry->d_ino = 2; entry->d_type = 2; entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        return 1;
    }
    if (index == 2) {
        entry->d_ino = 10; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "meminfo");
        return 1;
    }
    if (index == 3) {
        entry->d_ino = 11; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "uptime");
        return 1;
    }
    if (index == 4) {
        entry->d_ino = 13; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "version");
        return 1;
    }
    if (index == 5) {
        entry->d_ino = 14; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "cpuinfo");
        return 1;
    }
    if (index == 6) {
        entry->d_ino = 15; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "mounts");
        return 1;
    }
    if (index == 7) {
        entry->d_ino = 16; entry->d_type = 2; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "net");
        return 1;
    }
    if (index == 8) {
        entry->d_ino = 12; entry->d_type = 2; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "self");
        return 1;
    }
    if (index == 9) {
        entry->d_ino = 17; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "cmdline");
        return 1;
    }
    if (index == 10) {
        if (me && me->agent_id > 0) {
            /* Sandboxed agent cannot see /proc/agents */
            return proc_root_readdir(dir, 11, entry);
        }
        entry->d_ino = 18; entry->d_type = 2; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "agents");
        return 1;
    }
    if (index == 11) {
        entry->d_ino = 19; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "pci");
        return 1;
    }
    if (index == 12) {
        entry->d_ino = 20; entry->d_type = 2; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "sys");
        return 1;
    }
    if (index == 13) {
        entry->d_ino = 21; entry->d_type = 1; entry->d_size = 0;
        int p = 0; append_str(entry->d_name, &p, sizeof(entry->d_name), "stat");
        return 1;
    }

    /* index >= 14 corresponds to active processes */
    uint32_t target_idx = index - 14;
    uint32_t active_count = 0;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (p && p->pid > 0 && p->state != PROC_UNUSED && p->state != PROC_EXITED) {
            if (me && me->agent_id > 0 && p->agent_id != me->agent_id) {
                continue; /* Sandboxed agent only lists its own processes */
            }
            if (active_count == target_idx) {
                entry->d_ino = 100 + p->pid;
                entry->d_type = 2; /* directory */
                entry->d_size = 0;
                int pos = 0;
                append_uint(entry->d_name, &pos, sizeof(entry->d_name), (uint32_t)p->pid);
                return 1;
            }
            active_count++;
        }
    }

    return 0;
}

static const struct fs_ops proc_root_ops = {
    .lookup = proc_root_lookup,
    .readdir = proc_root_readdir,
    .stat = procfs_dir_stat
};

void procfs_init(void) {
    proc_root_vnode.type = VNODE_DIR;
    proc_root_vnode.size = 0;
    proc_root_vnode.fs_data = 0;
    proc_root_vnode.ops = &proc_root_ops;
    proc_root_vnode.refcount = 1000;
    proc_root_vnode.parent = 0;

    proc_meminfo_vnode.type = VNODE_FILE;
    proc_meminfo_vnode.size = 0;

    proc_kmutex_vnode.type = VNODE_FILE;
    proc_kmutex_vnode.size = 0;
    proc_kmutex_vnode.fs_data = 0;
    proc_kmutex_vnode.ops = &kmutex_proc_ops;
    proc_kmutex_vnode.refcount = 1000;
    proc_kmutex_vnode.parent = &proc_root_vnode;

    proc_stress_vnode.type = VNODE_FILE;
    proc_stress_vnode.size = 0;
    proc_stress_vnode.fs_data = 0;
    proc_stress_vnode.ops = &stress_proc_ops;
    proc_stress_vnode.refcount = 1000;
    proc_stress_vnode.parent = &proc_root_vnode;
    proc_meminfo_vnode.fs_data = 0;
    proc_meminfo_vnode.ops = &meminfo_ops;
    proc_meminfo_vnode.refcount = 1000;
    proc_meminfo_vnode.parent = &proc_root_vnode;

    proc_uptime_vnode.type = VNODE_FILE;
    proc_uptime_vnode.size = 0;
    proc_uptime_vnode.fs_data = 0;
    proc_uptime_vnode.ops = &uptime_ops;
    proc_uptime_vnode.refcount = 1000;
    proc_uptime_vnode.parent = &proc_root_vnode;

    proc_version_vnode.type = VNODE_FILE;
    proc_version_vnode.size = 0;
    proc_version_vnode.fs_data = 0;
    proc_version_vnode.ops = &version_ops;
    proc_version_vnode.refcount = 1000;
    proc_version_vnode.parent = &proc_root_vnode;

    proc_cpuinfo_vnode.type = VNODE_FILE;
    proc_cpuinfo_vnode.size = 0;
    proc_cpuinfo_vnode.fs_data = 0;
    proc_cpuinfo_vnode.ops = &cpuinfo_ops;
    proc_cpuinfo_vnode.refcount = 1000;
    proc_cpuinfo_vnode.parent = &proc_root_vnode;

    proc_stat_vnode.type = VNODE_FILE;
    proc_stat_vnode.size = 0;
    proc_stat_vnode.fs_data = 0;
    proc_stat_vnode.ops = &stat_ops;
    proc_stat_vnode.refcount = 1000;
    proc_stat_vnode.parent = &proc_root_vnode;

    proc_partitions_vnode.type = VNODE_FILE;
    proc_partitions_vnode.ops = &partitions_ops;
    proc_partitions_vnode.refcount = 1000;
    proc_partitions_vnode.parent = &proc_root_vnode;
    proc_filesystems_vnode.type = VNODE_FILE;
    proc_filesystems_vnode.ops = &filesystems_ops;
    proc_filesystems_vnode.refcount = 1000;
    proc_filesystems_vnode.parent = &proc_root_vnode;

    proc_mounts_vnode.type = VNODE_FILE;
    proc_mounts_vnode.size = 0;
    proc_mounts_vnode.fs_data = 0;
    proc_mounts_vnode.ops = &mounts_ops;
    proc_mounts_vnode.refcount = 1000;
    proc_mounts_vnode.parent = &proc_root_vnode;

    proc_global_cmdline_vnode.type = VNODE_FILE;
    proc_global_cmdline_vnode.size = 0;
    proc_global_cmdline_vnode.fs_data = 0;
    proc_global_cmdline_vnode.ops = &global_cmdline_ops;
    proc_global_cmdline_vnode.refcount = 1000;
    proc_global_cmdline_vnode.parent = &proc_root_vnode;

    proc_pci_vnode.type = VNODE_FILE;
    proc_pci_vnode.size = 0;
    proc_pci_vnode.fs_data = 0;
    proc_pci_vnode.ops = &proc_pci_ops;
    proc_pci_vnode.refcount = 1000;
    proc_pci_vnode.parent = &proc_root_vnode;

    proc_net_dir_vnode.type = VNODE_DIR;
    proc_net_dir_vnode.size = 0;
    proc_net_dir_vnode.fs_data = 0;
    proc_net_dir_vnode.ops = &proc_net_dir_ops;
    proc_net_dir_vnode.refcount = 1000;
    proc_net_dir_vnode.parent = &proc_root_vnode;

    proc_net_unix_vnode.type = VNODE_FILE;
    proc_net_unix_vnode.size = 0;
    proc_net_unix_vnode.fs_data = 0;
    proc_net_unix_vnode.ops = &net_unix_ops;
    proc_net_unix_vnode.refcount = 1000;
    proc_net_unix_vnode.parent = &proc_net_dir_vnode;

    proc_net_dev_vnode.type = VNODE_FILE;
    proc_net_dev_vnode.size = 0;
    proc_net_dev_vnode.fs_data = 0;
    proc_net_dev_vnode.ops = &net_dev_ops;
    proc_net_dev_vnode.refcount = 1000;
    proc_net_dev_vnode.parent = &proc_net_dir_vnode;

    proc_net_tcp_vnode.type = VNODE_FILE;
    proc_net_tcp_vnode.size = 0;
    proc_net_tcp_vnode.fs_data = 0;
    proc_net_tcp_vnode.ops = &net_tcp_ops;
    proc_net_tcp_vnode.refcount = 1000;
    proc_net_tcp_vnode.parent = &proc_net_dir_vnode;

    proc_net_udp_vnode.type = VNODE_FILE;
    proc_net_udp_vnode.size = 0;
    proc_net_udp_vnode.fs_data = 0;
    proc_net_udp_vnode.ops = &net_udp_ops;
    proc_net_udp_vnode.refcount = 1000;
    proc_net_udp_vnode.parent = &proc_net_dir_vnode;

    proc_net_arp_vnode.type = VNODE_FILE;
    proc_net_arp_vnode.size = 0;
    proc_net_arp_vnode.fs_data = 0;
    proc_net_arp_vnode.ops = &net_arp_ops;
    proc_net_arp_vnode.refcount = 1000;
    proc_net_arp_vnode.parent = &proc_net_dir_vnode;

    proc_net_route_vnode.type = VNODE_FILE;
    proc_net_route_vnode.size = 0;
    proc_net_route_vnode.fs_data = 0;
    proc_net_route_vnode.ops = &net_route_ops;
    proc_net_route_vnode.refcount = 1000;
    proc_net_route_vnode.parent = &proc_net_dir_vnode;

    proc_sys_dir_vnode.type = VNODE_DIR;
    proc_sys_dir_vnode.size = 0;
    proc_sys_dir_vnode.fs_data = 0;
    proc_sys_dir_vnode.ops = &proc_sys_dir_ops;
    proc_sys_dir_vnode.refcount = 1000;
    proc_sys_dir_vnode.parent = &proc_root_vnode;

    proc_sys_net_dir_vnode.type = VNODE_DIR;
    proc_sys_net_dir_vnode.size = 0;
    proc_sys_net_dir_vnode.fs_data = 0;
    proc_sys_net_dir_vnode.ops = &proc_sys_net_dir_ops;
    proc_sys_net_dir_vnode.refcount = 1000;
    proc_sys_net_dir_vnode.parent = &proc_sys_dir_vnode;

    proc_sys_net_killswitch_vnode.type = VNODE_FILE;
    proc_sys_net_killswitch_vnode.size = 0;
    proc_sys_net_killswitch_vnode.fs_data = 0;
    proc_sys_net_killswitch_vnode.ops = &net_killswitch_ops;
    proc_sys_net_killswitch_vnode.refcount = 1000;
    proc_sys_net_killswitch_vnode.parent = &proc_sys_net_dir_vnode;

    proc_self_dir_vnode.type = VNODE_DIR;
    proc_self_dir_vnode.size = 0;
    proc_self_dir_vnode.fs_data = (void*)(uintptr_t)-1;
    proc_self_dir_vnode.ops = &proc_pid_dir_ops;
    proc_self_dir_vnode.refcount = 1000;
    proc_self_dir_vnode.parent = &proc_root_vnode;

    proc_self_status_vnode.type = VNODE_FILE;
    proc_self_status_vnode.size = 0;
    proc_self_status_vnode.fs_data = (void*)(uintptr_t)-1;
    proc_self_status_vnode.ops = &status_ops;
    proc_self_status_vnode.refcount = 1000;
    proc_self_status_vnode.parent = &proc_self_dir_vnode;

    proc_self_cmdline_vnode.type = VNODE_FILE;
    proc_self_cmdline_vnode.size = 0;
    proc_self_cmdline_vnode.fs_data = (void*)(uintptr_t)-1;
    proc_self_cmdline_vnode.ops = &cmdline_ops;
    proc_self_cmdline_vnode.refcount = 1000;
    proc_self_cmdline_vnode.parent = &proc_self_dir_vnode;

    proc_self_exe_vnode.type = VNODE_FILE;
    proc_self_exe_vnode.size = 0;
    proc_self_exe_vnode.fs_data = (void*)(uintptr_t)-1;
    proc_self_exe_vnode.ops = &exe_ops;
    proc_self_exe_vnode.refcount = 1000;
    proc_self_exe_vnode.parent = &proc_self_dir_vnode;

    proc_self_maps_vnode.type = VNODE_FILE;
    proc_self_maps_vnode.size = 0;
    proc_self_maps_vnode.fs_data = (void*)(uintptr_t)-1;
    proc_self_maps_vnode.ops = &maps_ops;
    proc_self_maps_vnode.refcount = 1000;
    proc_self_maps_vnode.parent = &proc_self_dir_vnode;

    proc_self_fd_dir_vnode.type = VNODE_DIR;
    proc_self_fd_dir_vnode.size = 0;
    proc_self_fd_dir_vnode.fs_data = (void*)(uintptr_t)-1;
    proc_self_fd_dir_vnode.ops = &proc_fd_dir_ops;
    proc_self_fd_dir_vnode.refcount = 1000;
    proc_self_fd_dir_vnode.parent = &proc_self_dir_vnode;

    for (int i = 0; i < MAX_PROCESSES; i++) {
        proc_dir_vnodes[i].type = VNODE_DIR;
        proc_dir_vnodes[i].size = 0;
        proc_dir_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_dir_vnodes[i].ops = &proc_pid_dir_ops;
        proc_dir_vnodes[i].refcount = 1000;
        proc_dir_vnodes[i].parent = &proc_root_vnode;

        proc_status_vnodes[i].type = VNODE_FILE;
        proc_status_vnodes[i].size = 0;
        proc_status_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_status_vnodes[i].ops = &status_ops;
        proc_status_vnodes[i].refcount = 1000;
        proc_status_vnodes[i].parent = &proc_dir_vnodes[i];

        proc_cmdline_vnodes[i].type = VNODE_FILE;
        proc_cmdline_vnodes[i].size = 0;
        proc_cmdline_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_cmdline_vnodes[i].ops = &cmdline_ops;
        proc_cmdline_vnodes[i].refcount = 1000;
        proc_cmdline_vnodes[i].parent = &proc_dir_vnodes[i];

        proc_exe_vnodes[i].type = VNODE_FILE;
        proc_exe_vnodes[i].size = 0;
        proc_exe_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_exe_vnodes[i].ops = &exe_ops;
        proc_exe_vnodes[i].refcount = 1000;
        proc_exe_vnodes[i].parent = &proc_dir_vnodes[i];

        proc_maps_vnodes[i].type = VNODE_FILE;
        proc_maps_vnodes[i].size = 0;
        proc_maps_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_maps_vnodes[i].ops = &maps_ops;
        proc_maps_vnodes[i].refcount = 1000;
        proc_maps_vnodes[i].parent = &proc_dir_vnodes[i];

        proc_fd_dir_vnodes[i].type = VNODE_DIR;
        proc_fd_dir_vnodes[i].size = 0;
        proc_fd_dir_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_fd_dir_vnodes[i].ops = &proc_fd_dir_ops;
        proc_fd_dir_vnodes[i].refcount = 1000;
        proc_fd_dir_vnodes[i].parent = &proc_dir_vnodes[i];
    }

    proc_agents_dir_vnode.type = VNODE_DIR;
    proc_agents_dir_vnode.size = 0;
    proc_agents_dir_vnode.fs_data = 0;
    proc_agents_dir_vnode.ops = &proc_agents_dir_ops;
    proc_agents_dir_vnode.refcount = 1000;
    proc_agents_dir_vnode.parent = &proc_root_vnode;


    for (int i = 0; i < MAX_AGENTS; i++) {
        proc_agent_dir_vnodes[i].type = VNODE_DIR;
        proc_agent_dir_vnodes[i].size = 0;
        proc_agent_dir_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_agent_dir_vnodes[i].ops = &proc_agent_dir_ops;
        proc_agent_dir_vnodes[i].refcount = 1000;
        proc_agent_dir_vnodes[i].parent = &proc_agents_dir_vnode;

        proc_agent_status_vnodes[i].type = VNODE_FILE;
        proc_agent_status_vnodes[i].size = 0;
        proc_agent_status_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_agent_status_vnodes[i].ops = &agent_status_ops;
        proc_agent_status_vnodes[i].refcount = 1000;
        proc_agent_status_vnodes[i].parent = &proc_agent_dir_vnodes[i];

        proc_agent_caps_vnodes[i].type = VNODE_FILE;
        proc_agent_caps_vnodes[i].size = 0;
        proc_agent_caps_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_agent_caps_vnodes[i].ops = &agent_caps_ops;
        proc_agent_caps_vnodes[i].refcount = 1000;
        proc_agent_caps_vnodes[i].parent = &proc_agent_dir_vnodes[i];

        proc_agent_budget_vnodes[i].type = VNODE_FILE;
        proc_agent_budget_vnodes[i].size = 0;
        proc_agent_budget_vnodes[i].fs_data = (void*)(uintptr_t)i;
        proc_agent_budget_vnodes[i].ops = &agent_budget_ops;
        proc_agent_budget_vnodes[i].refcount = 1000;
        proc_agent_budget_vnodes[i].parent = &proc_agent_dir_vnodes[i];
    }
}

vnode_t* procfs_get_root(void) {
    return &proc_root_vnode;
}
