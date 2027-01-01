/*
 * MyFS in the kernel: the VFS side. The file system itself is in src/myfs, see docs/myfs.md.
 *
 * One lock per mount covers every call into the core. Data from and to programs goes through a
 * buffer outside the lock, because touching user memory can fault, and the fault may need this lock.
 */
#include "../filesystem.h"
#include "../driver.h"
#include "../io.h"
#include "../kheap.h"
#include "../kmutex.h"
#include "../pmm.h"
#include "../process.h"
#include "../rtc.h"
#include "../scheduler.h"
#include "../serial.h"
#include "../timer.h"
#include "../myfs/myfs_core.h"
#include <stdarg.h>
#include <string.h>

#define COPY_MAX        65536U
#define COMMIT_TICKS    500U    /* 5 seconds */

struct mount;

/* An inode that somebody uses */
typedef struct file {
    struct file* next;
    struct mount* m;
    vnode_t* vn;        /* the newest one; an older one may still wait in cleanup */
    uint64_t ino;
    uint32_t refs;      /* vnodes, those in cleanup too */
    uint32_t kind;      /* S_IFMT bits, they never change */
    int gone;           /* no name left: free the contents with the last vnode */
} file_t;

typedef struct mount {
    struct mount* next;
    mf_fs_t* fs;
    mf_sub_t* sub;
    file_t* files;
    block_device_t* dev;
    kmutex_t lock;
    uint32_t dev_id;
    uint32_t committed; /* tick */
    int reaping;        /* there may be deleted subvolumes to free */
} mount_t;

static const struct fs_ops myfs_ops;
static mount_t* s_mounts;       /* for the thread that commits */
static kmutex_t s_list_lock;
static int s_thread_wait;

/* ---- what the core needs ------------------------------------------------- */

void* mf_malloc(size_t size) { return kmalloc(size); }
void mf_free(void* p) { kfree(p); }

/* A damaged disk can cause a message with every read, so there is a limit */
void mf_log(const char* format, ...) {
    static uint32_t since, count;
    const uint32_t now = timer_get_ticks();
    if (now - since > 1000) {
        since = now;
        count = 0;
    }
    if (++count > 20) {
        if (count == 21) kprintf("myfs: more messages are left out for 10 seconds\n");
        return;
    }
    va_list args;
    va_start(args, format);
    kvprintf_all(format, args);
    va_end(args);
}

static int dev_read(void* ctx, uint64_t block, uint32_t count, void* buf) {
    return block_read(ctx, block * MF_BLOCK, buf, count * MF_BLOCK);
}

static int dev_write(void* ctx, uint64_t block, uint32_t count, const void* buf) {
    return block_write(ctx, block * MF_BLOCK, buf, count * MF_BLOCK);
}

static int dev_flush(void* ctx) { return block_flush(ctx); }

static mf_time_t dev_now(void* ctx) {
    (void)ctx;
    mf_time_t t = { rtc_get_epoch(), 0, 0 };
    return t;
}

static void lock(mount_t* m) {
    kmutex_lock(&m->lock);
    kmutex_begin_long_op(&m->lock); /* a slow disk is no reason for a warning */
}

static void unlock(mount_t* m) {
    kmutex_end_long_op(&m->lock);
    kmutex_unlock(&m->lock);
}

/* ---- vnodes -------------------------------------------------------------- */

static file_t* find(mount_t* m, uint64_t ino) {
    file_t* f = m->files;
    while (f && f->ino != ino) f = f->next;
    return f;
}

static void drop(file_t* f) {
    mount_t* m = f->m;
    if (--f->refs) return;
    for (file_t** at = &m->files; *at; at = &(*at)->next)
        if (*at == f) { *at = f->next; break; }
    /* If this fails, the inode is still on the list of deleted ones, and the next mount frees it */
    if (f->gone) mf_evict(m->fs, m->sub, f->ino);
    kfree(f);
}

static int get_vnode(mount_t* m, uint64_t ino, vnode_t** out) {
    mf_inode_t i;
    int rc = mf_getattr(m->fs, m->sub, ino, &i);
    if (rc != 0) return rc == -ENOENT ? -EIO : rc; /* a name without an inode */
    file_t* f = find(m, ino);
    if (f) {
        uint64_t flags = irq_save();
        vnode_t* vn = f->vn;
        /* A count of -1 means that its cleanup is waiting for our lock */
        if (vn && vn->refcount > 0 && vn->refcount < 400) {
            vn->refcount++;
            irq_restore(flags);
            *out = vn;
            return 0;
        }
        irq_restore(flags);
    } else {
        f = kmalloc(sizeof(*f));
        if (!f) return -ENOMEM;
        memset(f, 0, sizeof(*f));
        f->m = m;
        f->ino = ino;
        f->kind = i.mode & S_IFMT;
        f->gone = i.links == 0;
        f->next = m->files;
        m->files = f;
    }
    f->refs++;
    vnode_t* vn = vnode_alloc(S_ISDIR(i.mode) ? VNODE_DIR : VNODE_FILE, &myfs_ops, f);
    if (!vn) {
        drop(f);
        return -ENFILE;
    }
    vn->size = S_ISDIR(i.mode) ? 0 : i.size;
    f->vn = vn;
    *out = vn;
    return 0;
}

/* The last name of an inode went away. Its contents stay as long as somebody has it open. */
static void last_name_gone(mount_t* m, uint64_t ino) {
    if (!ino) return;
    file_t* f = find(m, ino);
    if (f) f->gone = 1;
    else mf_evict(m->fs, m->sub, ino);
}

static int myfs_cleanup(vnode_t* vn) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    lock(m);
    if (f->vn && f->vn->refcount <= 0) f->vn = 0; /* a newer vnode may have taken its place */
    drop(f);
    unlock(m);
    return 0;
}

/* ---- names --------------------------------------------------------------- */

static int myfs_lookup(vnode_t* vn, const char* name, vnode_t** out) {
    file_t* d = vn->fs_data;
    mount_t* m = d->m;
    uint64_t ino;
    uint8_t type;
    if (!S_ISDIR(d->kind)) return -ENOTDIR;
    lock(m);
    int rc = mf_lookup(m->fs, m->sub, d->ino, name, &ino, &type);
    if (rc == 0) rc = get_vnode(m, ino, out);
    unlock(m);
    return rc;
}

static int make(vnode_t* vn, const char* name, uint32_t mode, const char* target, vnode_t** out) {
    file_t* d = vn->fs_data;
    mount_t* m = d->m;
    uint64_t ino;
    lock(m);
    int rc = d->gone ? -ENOENT : mf_create(m->fs, m->sub, d->ino, name, mode, 0, 0, target, &ino);
    if (rc == 0 && out) rc = get_vnode(m, ino, out);
    unlock(m);
    return rc;
}

static int myfs_create(vnode_t* dir, const char* name, vnode_t** out) { return make(dir, name, S_IFREG | 0644, 0, out); }
static int myfs_mkdir(vnode_t* dir, const char* name, vnode_t** out) { return make(dir, name, S_IFDIR | 0755, 0, out); }
static int myfs_symlink(vnode_t* dir, const char* name, const char* target) { return make(dir, name, S_IFLNK | 0777, target, 0); }

static int remove_name(vnode_t* vn, const char* name, int is_dir) {
    file_t* d = vn->fs_data;
    mount_t* m = d->m;
    uint64_t gone = 0;
    lock(m);
    int rc = mf_unlink(m->fs, m->sub, d->ino, name, is_dir, &gone);
    if (rc == 0) last_name_gone(m, gone);
    unlock(m);
    return rc;
}

static int myfs_unlink(vnode_t* dir, const char* name) { return remove_name(dir, name, 0); }
static int myfs_rmdir(vnode_t* dir, const char* name) { return remove_name(dir, name, 1); }

static int myfs_link(vnode_t* vn, const char* name, vnode_t* node) {
    if (node->ops != &myfs_ops) return -EXDEV;
    file_t *d = vn->fs_data, *f = node->fs_data;
    mount_t* m = d->m;
    if (f->m != m) return -EXDEV;
    if (S_ISDIR(f->kind)) return -EPERM;
    lock(m);
    int rc = d->gone || f->gone ? -ENOENT : mf_link(m->fs, m->sub, f->ino, d->ino, name);
    unlock(m);
    return rc;
}

static int myfs_rename(vnode_t* from, const char* old_name, vnode_t* to, const char* new_name) {
    if (to->ops != &myfs_ops) return -EXDEV;
    file_t *a = from->fs_data, *b = to->fs_data;
    mount_t* m = a->m;
    uint64_t gone = 0;
    if (b->m != m) return -EXDEV;
    lock(m);
    int rc = b->gone ? -ENOENT : mf_rename(m->fs, m->sub, a->ino, old_name, b->ino, new_name, &gone);
    if (rc == 0) last_name_gone(m, gone);
    unlock(m);
    return rc;
}

static int myfs_readdir(vnode_t* vn, uint64_t pos, struct dirent* entry) {
    file_t* d = vn->fs_data;
    mount_t* m = d->m;
    if (!S_ISDIR(d->kind)) return -ENOTDIR;
    mf_dirent_t* e = kmalloc(sizeof(*e));
    if (!e) return -ENOMEM;
    mf_inode_t i;
    lock(m);
    int rc = mf_readdir(m->fs, m->sub, d->ino, pos, e);
    if (rc == 1 && (e->type != MF_DT_FILE || mf_getattr(m->fs, m->sub, e->ino, &i) != 0)) i.size = 0;
    unlock(m);
    if (rc == 1) {
        entry->d_ino = e->ino;
        entry->d_next = e->next;
        entry->d_type = e->type == MF_DT_DIR ? 2 : 1;
        entry->d_link = e->type == MF_DT_LINK ? 1 : 2;
        entry->d_size = i.size;
        memcpy(entry->d_name, e->name, sizeof(entry->d_name));
    }
    kfree(e);
    return rc;
}

/* ---- contents ------------------------------------------------------------ */

static int is_kernel_memory(const void* p) { return (uint64_t)p >= 0xFFFF800000000000ULL; }

/* A buffer for one piece of a transfer, smaller if memory is short */
static uint8_t* copy_buffer(uint32_t count, uint32_t* size) {
    for (*size = count < COPY_MAX ? count : COPY_MAX;; *size /= 2) {
        uint8_t* p = kmalloc(*size);
        if (p || *size <= 1024) return p;
    }
}

static int myfs_read(vnode_t* vn, uint64_t offset, uint8_t* buf, uint32_t count) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    if (S_ISDIR(f->kind)) return -EISDIR;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    if (count == 0) return 0;
    if (S_ISLNK(f->kind)) { /* its target */
        char* text = kmalloc(MF_INLINE_MAX + 1);
        if (!text) return -ENOMEM;
        lock(m);
        int rc = mf_readlink(m->fs, m->sub, f->ino, text, MF_INLINE_MAX + 1);
        unlock(m);
        if (rc >= 0) {
            rc = offset >= (uint64_t)rc ? 0 : (int)((uint64_t)rc - offset);
            if ((uint32_t)rc > count) rc = (int)count;
            memcpy(buf, text + (rc ? offset : 0), (size_t)rc);
        }
        kfree(text);
        return rc;
    }
    if (offset >= vn->size) return 0;
    if (count > vn->size - offset) count = (uint32_t)(vn->size - offset); /* no large buffer for a small file */
    uint32_t size = 1U << 20, done = 0; /* let others have the lock from time to time */
    uint8_t* copy = 0;
    if (!is_kernel_memory(buf) && !(copy = copy_buffer(count, &size))) return -ENOMEM;
    int64_t rc = 0;
    while (done < count) {
        uint32_t n = count - done < size ? count - done : size;
        lock(m);
        rc = mf_read(m->fs, m->sub, f->ino, offset + done, copy ? copy : buf + done, n);
        unlock(m);
        if (rc <= 0) break;
        if (copy) memcpy(buf + done, copy, (size_t)rc);
        done += (uint32_t)rc;
    }
    kfree(copy);
    return done ? (int)done : (int)rc;
}

static int myfs_write(vnode_t* vn, uint64_t offset, const uint8_t* buf, uint32_t count) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    if (S_ISDIR(f->kind)) return -EISDIR;
    if (!S_ISREG(f->kind)) return -EINVAL;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    if (count == 0) return 0;
    uint32_t size = 1U << 20, done = 0;
    uint8_t* copy = 0;
    if (!is_kernel_memory(buf) && !(copy = copy_buffer(count, &size))) return -ENOMEM;
    int64_t rc = 0;
    while (done < count) {
        uint32_t n = count - done < size ? count - done : size;
        if (copy) memcpy(copy, buf + done, n);
        lock(m);
        rc = mf_write(m->fs, m->sub, f->ino, offset + done, copy ? copy : buf + done, n);
        if (rc > 0 && offset + done + (uint64_t)rc > vn->size) vn->size = offset + done + (uint64_t)rc;
        unlock(m);
        if (rc <= 0) break;
        done += (uint32_t)rc;
    }
    kfree(copy);
    return done ? (int)done : (int)rc;
}

static int myfs_truncate(vnode_t* vn, uint64_t length) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    if (S_ISDIR(f->kind)) return -EISDIR;
    if (!S_ISREG(f->kind)) return -EINVAL;
    lock(m);
    int rc = mf_truncate(m->fs, m->sub, f->ino, length);
    if (rc == 0) vn->size = length;
    unlock(m);
    return rc;
}

static int myfs_chmod(vnode_t* vn, uint32_t mode) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    mf_inode_t i;
    i.mode = mode;
    lock(m);
    int rc = mf_setattr(m->fs, m->sub, f->ino, &i, MF_SET_MODE);
    unlock(m);
    return rc;
}

static int myfs_stat(vnode_t* vn, struct stat* st) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    mf_inode_t i;
    lock(m);
    int rc = mf_getattr(m->fs, m->sub, f->ino, &i);
    unlock(m);
    if (rc != 0) return rc;
    memset(st, 0, sizeof(*st));
    st->st_dev = m->dev_id;
    st->st_ino = f->ino;
    st->st_mode = i.mode;
    st->st_nlink = i.links;
    st->st_uid = i.uid;
    st->st_gid = i.gid;
    st->st_size = i.size;
    st->st_blksize = MF_BLOCK;
    st->st_blocks = i.blocks * (MF_BLOCK / 512);
    st->st_atime = (uint32_t)i.atime.sec;
    st->st_mtime = (uint32_t)i.mtime.sec;
    st->st_ctime = (uint32_t)i.ctime.sec;
    st->st_atime_nsec = i.atime.nsec;
    st->st_mtime_nsec = i.mtime.nsec;
    st->st_ctime_nsec = i.ctime.nsec;
    return 0;
}

static const struct fs_ops myfs_ops = {
    .lookup = myfs_lookup, .read = myfs_read, .write = myfs_write, .create = myfs_create, .mkdir = myfs_mkdir,
    .unlink = myfs_unlink, .rmdir = myfs_rmdir, .rename = myfs_rename, .readdir = myfs_readdir, .truncate = myfs_truncate,
    .stat = myfs_stat, .cleanup = myfs_cleanup, .symlink = myfs_symlink, .link = myfs_link, .chmod = myfs_chmod,
};

/* ---- mounting ------------------------------------------------------------ */

static int commit(mount_t* m) {
    m->committed = timer_get_ticks();
    return mf_commit(m->fs);
}

static void sleep_until(uint32_t deadline) {
    process_t* me = scheduler_current();
    uint64_t f = irq_save();
    timer_sleep_enqueue(me, deadline);
    scheduler_sleep_channel_irq(&s_thread_wait, f);
    timer_sleep_dequeue(me);
}

/* What was not asked for with fsync is on the disk after 5 seconds */
static void commit_thread(void) {
    for (;;) {
        kmutex_lock(&s_list_lock);
        kmutex_begin_long_op(&s_list_lock);
        for (mount_t* m = s_mounts; m; m = m->next) {
            lock(m);
            if (m->reaping && !m->fs->read_only) m->reaping = mf_sub_reap(m->fs, 256) == 1;
            if (timer_get_ticks() - m->committed >= COMMIT_TICKS) commit(m);
            unlock(m);
        }
        kmutex_end_long_op(&s_list_lock);
        kmutex_unlock(&s_list_lock);
        sleep_until(timer_get_ticks() + 100);
    }
}

/* The value of name= in a list of options. -ENOENT: not there */
static int option(const char* options, const char* name, char* out, size_t cap) {
    const size_t len = strlen(name);
    for (const char* o = options; *o;) {
        size_t n = 0;
        while (o[n] && o[n] != ',') n++;
        if (n >= len && strncmp(o, name, len) == 0 && (n == len || o[len] == '=')) {
            const size_t v = n > len ? n - len - 1 : 0;
            if (v >= cap) return -EINVAL;
            memcpy(out, o + n - v, v);
            out[v] = '\0';
            return 0;
        }
        o += n + (o[n] == ',');
    }
    return -ENOENT;
}

static int myfs_probe(block_device_t* dev) {
    mf_super_t s;
    for (uint32_t i = 0; i < MF_SLOTS; i++)
        if (block_read(dev, (uint64_t)(MF_FIRST_SUPER + i) * MF_BLOCK, &s, sizeof(s)) == 0 && s.magic == MF_SUPER_MAGIC) return 1;
    return 0;
}

static int myfs_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    static uint32_t s_next_id;
    char name[65];
    uint64_t id = 1;
    mount_t* m = kmalloc(sizeof(*m));
    if (!m) return -ENOMEM;
    memset(m, 0, sizeof(*m));
    m->dev = dev;
    m->dev_id = 0x20000 + __sync_fetch_and_add(&s_next_id, 1) % 0x10000;
    m->committed = timer_get_ticks();
    kmutex_init(&m->lock, "myfs");
    const mf_dev_t d = { dev, dev->sectors / (MF_BLOCK / 512), dev_read, dev_write, dev_flush, dev_now };
    uint32_t flags = read_only ? MF_MOUNT_RO : 0;
    if (option(options, "rollback", name, sizeof(name)) == 0) flags |= MF_MOUNT_ROLLBACK;
    lock(m);
    int rc = mf_mount(&d, flags, &m->fs);
    if (rc == 0) {
        /* 1/64 of the free memory for nodes, and the same for changed ones; between 256 KB and 4 MB */
        uint64_t n = pmm_free_count() / 64;
        m->fs->clean_max = m->fs->dirty_max = n < 64 ? 64 : n > 1024 ? 1024 : (uint32_t)n;
        const int want = option(options, "subvol", name, sizeof(name));
        rc = want == 0 ? mf_sub_find(m->fs, name, &id) : want == -ENOENT ? 0 : want;
        if (rc == 0) rc = mf_sub_get(m->fs, id, &m->sub);
        if (rc == 0) rc = mf_orphans(m->fs, m->sub);
        if (rc == 0) rc = get_vnode(m, MF_ROOT_INO, root);
        if (rc != 0) mf_unmount(m->fs);
    }
    unlock(m);
    if (rc != 0) {
        kmutex_destroy(&m->lock);
        kfree(m);
        return rc;
    }
    m->reaping = 1;
    kmutex_lock(&s_list_lock);
    m->next = s_mounts;
    s_mounts = m;
    kmutex_unlock(&s_list_lock);
    *state = m;
    return 0;
}

static int myfs_sync(void* state) {
    mount_t* m = state;
    lock(m);
    int rc = commit(m);
    unlock(m);
    return rc;
}

static int myfs_unmount(void* state, vnode_t* root) {
    mount_t* m = state;
    /* The thread holds this lock while it uses a mount */
    kmutex_lock(&s_list_lock);
    kmutex_begin_long_op(&s_list_lock);
    lock(m);
    int busy = root->refcount > 1;
    for (file_t* f = m->files; f; f = f->next)
        if (f->ino != MF_ROOT_INO) busy = 1;
    if (!busy) {
        for (mount_t** at = &s_mounts; *at; at = &(*at)->next)
            if (*at == m) { *at = m->next; break; }
    }
    unlock(m);
    kmutex_end_long_op(&s_list_lock);
    kmutex_unlock(&s_list_lock);
    if (busy) return -EBUSY;
    vnode_unref(root);
    lock(m);
    int rc = commit(m);
    if (rc != 0) kprintf("myfs: the last changes could not be written (error %d)\n", rc);
    mf_unmount(m->fs);
    unlock(m);
    kmutex_destroy(&m->lock);
    kfree(m);
    return 0;
}

static filesystem_t myfs_filesystem = {
    .name = "myfs", .needs_device = 1, .can_write = 1, .probe = myfs_probe,
    .mount = myfs_mount, .sync = myfs_sync, .unmount = myfs_unmount,
};
FILESYSTEM(myfs_filesystem);

static int myfs_init(void) {
    kmutex_init(&s_list_lock, "myfs_mounts");
    return kthread_at_boot("myfs", commit_thread);
}
DRIVER_INIT_EARLY(myfs_init);
