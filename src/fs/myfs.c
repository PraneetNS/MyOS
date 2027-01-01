/*
 * MyFS in the kernel: the VFS side. The file system itself is in src/myfs, see docs/myfs.md.
 *
 * One lock per mount covers every call into the core. Data from and to programs goes through a
 * buffer outside the lock, because touching user memory can fault, and the fault may need this lock.
 *
 * The contents of files are in the page cache (pagecache.h). write only changes pages there; write_back() gives
 * them to the core, which finds a place for them. It runs before every commit and always for all files, so a
 * commit has the state after one of the operations, never a part of it. The space is promised in advance.
 */
#include "../filesystem.h"
#include "../driver.h"
#include "../io.h"
#include "../kheap.h"
#include "../kmutex.h"
#include "../pagecache.h"
#include "../paging.h"
#include "../pmm.h"
#include "../process.h"
#include "../clock.h"
#include "../scheduler.h"
#include "../serial.h"
#include "../timer.h"
#include "../vma.h"
#include "../vmm.h"
#include "../myfs/myfs_core.h"
#include "../myfs/myfs_ioctl.h"
#include "../uaccess.h"
#include <stdarg.h>
#include <string.h>

#define COPY_MAX        65536U
#define COMMIT_TICKS    500U    /* 5 seconds */
#define BATCH           128U    /* pages, for reading ahead and writing; one extent */
#define FILE_BUCKETS    256U

struct mount;

/* An inode that somebody uses, or that has pages in memory */
typedef struct file {
    pc_file_t pc;           /* first */
    struct file* next_dirty;
    int on_dirty;
    uint64_t size;          /* the disk may not know it yet */
    mf_time_t mtime;        /* of the unwritten changes */
    uint32_t ahead_at, ahead; /* reading in sequence: the next page, and how many at once */
    struct file* next;
    struct mount* m;
    vnode_t* vn;        /* the newest one; an older one may still wait in cleanup */
    uint64_t ino;
    uint32_t refs;      /* vnodes, those in cleanup too; 0: only the pages are left */
    uint32_t kind;      /* S_IFMT bits, they never change */
    int gone;           /* no name left: free the contents with the last vnode */
} file_t;

typedef struct mount {
    struct mount* next;
    mf_fs_t* fs;
    mf_sub_t* sub;
    file_t* files[FILE_BUCKETS];
    file_t* dirty;          /* files with unwritten pages */
    uint32_t dirty_files, dirty_pages, dirty_limit;
    const mf_time_t* now;   /* while writing back: the time of the change */
    uint8_t* spare;         /* a page for when memory is short */
    uint8_t* stage;         /* writes of blocks side by side are collected here; may be 0 */
    uint64_t stage_at;
    uint32_t stage_count;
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

/* Many small files, and the nodes of a commit, mostly get places side by side: one request instead of many */
static int stage_out(mount_t* m) {
    const uint32_t n = m->stage_count;
    m->stage_count = 0;
    return n ? block_write(m->dev, m->stage_at * MF_BLOCK, m->stage, n * MF_BLOCK) : 0;
}

static int dev_read(void* ctx, uint64_t block, uint32_t count, void* buf) {
    mount_t* m = ctx;
    int rc = 0;
    if (m->stage_count && block < m->stage_at + m->stage_count && m->stage_at < block + count) rc = stage_out(m);
    return rc != 0 ? rc : block_read(m->dev, block * MF_BLOCK, buf, count * MF_BLOCK);
}

static int dev_write(void* ctx, uint64_t block, uint32_t count, const void* buf) {
    mount_t* m = ctx;
    if (m->stage_count && (block != m->stage_at + m->stage_count || m->stage_count + count > BATCH)) {
        int rc = stage_out(m);
        if (rc != 0) return rc;
    }
    if (!m->stage || count >= BATCH) return block_write(m->dev, block * MF_BLOCK, buf, count * MF_BLOCK);
    if (!m->stage_count) m->stage_at = block;
    memcpy(m->stage + m->stage_count * MF_BLOCK, buf, count * MF_BLOCK);
    m->stage_count += count;
    return 0;
}

static int dev_flush(void* ctx) {
    int rc = stage_out(ctx);
    return rc != 0 ? rc : block_flush(((mount_t*)ctx)->dev);
}

static int dev_discard(void* ctx, uint64_t block, uint32_t count) {
    return block_discard(((mount_t*)ctx)->dev, block * MF_BLOCK, (uint64_t)count * MF_BLOCK);
}

static mf_time_t time_now(void) {
    const uint64_t ns = clock_ns();
    mf_time_t t = { (int64_t)(clock_real_sec() + ns / NS_PER_SEC), (uint32_t)(ns % NS_PER_SEC), 0 };
    return t;
}

static mf_time_t dev_now(void* ctx) {
    const mount_t* m = ctx;
    return m->now ? *m->now : time_now();
}

static void lock(mount_t* m) {
    kmutex_lock(&m->lock);
    kmutex_begin_long_op(&m->lock); /* a slow disk is no reason for a warning */
}

static void unlock(mount_t* m) {
    kmutex_end_long_op(&m->lock);
    kmutex_unlock(&m->lock);
}

/* ---- unwritten pages ----------------------------------------------------- */

/* Each vnode of the file may be mapped in any process */
static void for_mappings(pc_file_t* f, uint32_t index, uint64_t phys, int unmap) {
    const uint64_t offset = (uint64_t)index * FRAME_SIZE;
    for (int i = 0; i < MAX_PROCESSES; i++) { /* interrupts are off */
        process_t* p = process_table_entry(i);
        if (!p || p->state == PROC_UNUSED || p->state == PROC_EMBRYO || p->state == PROC_ZOMBIE || p->exiting) continue;
        for (vma_t* v = vma_head(p); v; v = v->next) {
            if (!vma_maps_cache(v) || v->file->ops != &myfs_ops || v->file->fs_data != f ||
                offset < v->offset || offset - v->offset >= v->end - v->start) continue;
            const uint64_t va = v->start + (offset - v->offset);
            if (!unmap) vmm_write_protect(&p->as, va, phys);
            else if (vmm_virt_to_phys(&p->as, va) == phys) vmm_unmap_user_page(&p->as, va);
        }
    }
}

static void protect_page(pc_file_t* f, uint32_t index, uint64_t phys) { for_mappings(f, index, phys, 0); }
static void unmap_page(pc_file_t* f, uint32_t index, uint64_t phys) { for_mappings(f, index, phys, 1); }

/* What the core must keep free for us: the pages, and some room for the trees */
static void promise(mount_t* m) { m->fs->promised = m->dirty_pages + m->dirty_files; }

static void made_dirty(file_t* f, uint32_t index) {
    mount_t* m = f->m;
    f->mtime = time_now();
    if (!pc_mark_dirty(&f->pc, index)) return;
    m->dirty_pages++;
    if (!f->on_dirty) {
        f->on_dirty = 1;
        f->next_dirty = m->dirty;
        m->dirty = f;
        m->dirty_files++;
    }
    promise(m);
}

static void drop_pages(file_t* f, uint32_t first) {
    mount_t* m = f->m;
    const uint32_t before = f->pc.dirty_count;
    pc_drop(&f->pc, first, unmap_page);
    m->dirty_pages -= before - f->pc.dirty_count;
    if (f->on_dirty && f->pc.dirty_count == 0) {
        for (file_t** at = &m->dirty; *at; at = &(*at)->next_dirty)
            if (*at == f) { *at = f->next_dirty; break; }
        f->on_dirty = 0;
        m->dirty_files--;
    }
    promise(m);
}

/* All unwritten pages of a file. -ENOMEM: try again later; other errors: they are lost, and the log says so. */
static int write_file(mount_t* m, file_t* f, uint8_t* buf, uint32_t room) {
    int result = 0;
    uint32_t first, index;
    pc_sort_dirty(&f->pc);
    m->now = &f->mtime;
    while (pc_clean_first(&f->pc, 0, 1, buf, &first, protect_page)) {
        uint32_t n = 1;
        while (n < room && pc_clean_first(&f->pc, first + n, 0, buf + n * FRAME_SIZE, &index, protect_page)) n++;
        m->dirty_pages -= n;
        const uint64_t at = (uint64_t)first * FRAME_SIZE;
        if (at >= f->size) continue;
        uint64_t len = (uint64_t)n * FRAME_SIZE;
        if (len > f->size - at) len = f->size - at;
        int64_t done = 0;
        while ((uint64_t)done < len) {
            const int64_t rc = mf_write(m->fs, m->sub, f->ino, at + (uint64_t)done, buf + done, (uint32_t)(len - (uint64_t)done));
            if (rc <= 0) {
                result = rc ? (int)rc : -EIO;
                break;
            }
            done += rc;
        }
        if ((uint64_t)done == len) continue;
        if (result == -ENOMEM) {
            for (uint32_t i = 0; i < n; i++) m->dirty_pages += (uint32_t)pc_mark_dirty(&f->pc, first + i);
            break;
        }
        kprintf("myfs: contents of inode %lu could not be written (error %d)\n", (unsigned long)f->ino, result);
    }
    m->now = 0;
    return result;
}

/* The core calls this before each commit. The lock is held. */
static int write_back(mf_fs_t* fs) {
    mount_t* m = fs->user;
    if (!m->dirty || fs->writing_back) return 0;
    int result = 0;
    uint32_t room = BATCH;
    uint8_t* buf = 0;
    while (room > 1 && !(buf = kmalloc(room * FRAME_SIZE))) room /= 2;
    if (!buf) room = 1;
    fs->writing_back = 1;
    /* In the order in which they were first changed: small files of one folder come to lie side by side */
    file_t* list = 0;
    while (m->dirty) {
        file_t* f = m->dirty;
        m->dirty = f->next_dirty;
        f->next_dirty = list;
        list = f;
    }
    m->dirty_files = 0;
    while (list) {
        file_t* f = list;
        list = f->next_dirty;
        f->on_dirty = 0;
        const int rc = write_file(m, f, buf ? buf : m->spare, room);
        if (rc != 0 && result != -ENOMEM) result = rc;
        if (f->pc.dirty_count) {
            f->on_dirty = 1;
            f->next_dirty = m->dirty;
            m->dirty = f;
            m->dirty_files++;
        }
    }
    fs->writing_back = 0;
    promise(m);
    kfree(buf);
    return result;
}

/* ---- vnodes -------------------------------------------------------------- */

static file_t* find(mount_t* m, uint64_t ino) {
    file_t* f = m->files[ino % FILE_BUCKETS];
    while (f && f->ino != ino) f = f->next;
    return f;
}

static void free_file(file_t* f) {
    for (file_t** at = &f->m->files[f->ino % FILE_BUCKETS]; *at; at = &(*at)->next)
        if (*at == f) { *at = f->next; break; }
    kfree(f);
}

/* Without a name and without users */
static void end_of_file(file_t* f) {
    drop_pages(f, 0);
    /* If this fails, the inode is still on the list of deleted ones, and the next mount frees it */
    mf_evict(f->m->fs, f->m->sub, f->ino);
    free_file(f);
}

static void drop(file_t* f) {
    if (--f->refs) return;
    if (f->gone) end_of_file(f);
    else if (f->pc.count == 0) free_file(f);
}

/* The pages of these files went when memory was short */
static void sweep(mount_t* m) {
    for (uint32_t i = 0; i < FILE_BUCKETS; i++)
        for (file_t *f = m->files[i], *next; f; f = next) {
            next = f->next;
            if (!f->refs && !f->pc.count) free_file(f);
        }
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
        f->size = i.size;
        f->gone = i.links == 0;
        f->next = m->files[ino % FILE_BUCKETS];
        m->files[ino % FILE_BUCKETS] = f;
    }
    f->refs++;
    vnode_t* vn = vnode_alloc(S_ISDIR(i.mode) ? VNODE_DIR : VNODE_FILE, &myfs_ops, f);
    if (!vn) {
        drop(f);
        return -ENFILE;
    }
    vn->size = S_ISDIR(i.mode) ? 0 : f->size;
    f->vn = vn;
    *out = vn;
    return 0;
}

/* The last name of an inode went away. Its contents stay as long as somebody has it open. */
static void last_name_gone(mount_t* m, uint64_t ino) {
    if (!ino) return;
    file_t* f = find(m, ino);
    if (!f) {
        mf_evict(m->fs, m->sub, ino);
        return;
    }
    f->gone = 1;
    if (!f->refs) end_of_file(f);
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
    const file_t* open = rc == 1 && e->type == MF_DT_FILE ? find(m, e->ino) : 0;
    if (open) i.size = open->size;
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

static uint32_t pages_for(uint64_t bytes) { return (uint32_t)((bytes + FRAME_SIZE - 1) / FRAME_SIZE); }

/* Page `index` of the file from the disk, and up to `want` in all into the cache. The lock is held. On success a
 * frame with a reference; it may not be in the cache if memory is short. */
static int fill(file_t* f, uint32_t index, uint32_t want, uint64_t* frame) {
    mount_t* m = f->m;
    mf_inode_t i;
    if ((*frame = pc_get(&f->pc, index)) != 0) return 0; /* somebody else was faster */
    int rc = mf_getattr(m->fs, m->sub, f->ino, &i);
    if (rc != 0) return rc;
    const uint64_t at = (uint64_t)index * FRAME_SIZE;
    const uint64_t on_disk = i.size > at ? i.size - at : 0;
    if (want > pages_for(f->size) - index) want = pages_for(f->size) - index;
    if (want > BATCH) want = BATCH;
    if (want == 0) want = 1;
    uint8_t* buf = 0;
    if (on_disk <= FRAME_SIZE) want = 1;
    while (want > 1 && !(buf = kmalloc(want * FRAME_SIZE))) want /= 2;
    if (!buf) buf = m->spare;
    const uint32_t bytes = want * FRAME_SIZE;
    const uint32_t expect = on_disk < bytes ? (uint32_t)on_disk : bytes;
    int64_t got = expect ? mf_read(m->fs, m->sub, f->ino, at, buf, expect) : 0;
    if (got >= 0) {
        uint32_t good = want;
        if ((uint32_t)got < expect) good = (uint32_t)got / FRAME_SIZE; /* a damaged block behind */
        else memset(buf + got, 0, bytes - (uint32_t)got);
        if (good == 0) rc = -EIO;
        for (uint32_t k = 0; k < good; k++) {
            uint64_t there = k ? pc_get(&f->pc, index + k) : 0;
            if (there) { /* may be newer than the disk */
                pmm_unref(there);
                continue;
            }
            uint64_t phys = pc_new_frame();
            const int cached = phys != 0;
            if (!phys && k == 0) phys = pmm_alloc_frame();
            if (!phys) {
                if (k == 0) rc = -ENOMEM;
                break;
            }
            memcpy(P2V(phys), buf + k * FRAME_SIZE, FRAME_SIZE);
            if (k == 0) {
                pmm_ref(phys); /* for the caller */
                *frame = phys;
            }
            if (!cached) pmm_unref(phys);
            else if (pc_add(&f->pc, index + k, phys) != 0) break;
        }
    } else {
        rc = (int)got;
    }
    if (buf != m->spare) kfree(buf);
    return rc;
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
    uint32_t done = 0;
    while (done < count) {
        const uint64_t at = offset + done, size = f->size;
        if (at >= size) break;
        const uint32_t index = (uint32_t)(at / FRAME_SIZE), skip = (uint32_t)(at % FRAME_SIZE);
        uint32_t n = FRAME_SIZE - skip;
        if (n > count - done) n = count - done;
        if (n > size - at) n = (uint32_t)(size - at);
        uint64_t frame = pc_get(&f->pc, index);
        if (!frame) {
            lock(m);
            const uint32_t wanted = pages_for((uint64_t)skip + (count - done));
            f->ahead = index == f->ahead_at || index == 0 ? (f->ahead ? f->ahead * 2 : 8) : 0;
            if (f->ahead > BATCH) f->ahead = BATCH;
            const int rc = fill(f, index, wanted > f->ahead ? wanted : f->ahead, &frame);
            unlock(m);
            if (rc != 0) return done ? (int)done : rc;
        }
        f->ahead_at = index + 1;
        /* The reference keeps the frame, so this can fault and wait */
        memcpy(buf + done, (const uint8_t*)P2V(frame) + skip, n);
        pmm_unref(frame);
        done += n;
    }
    return (int)done;
}

/* The rest of the last page gets visible when the file grows, and programs can have written there */
static void clear_tail(file_t* f) {
    const uint32_t tail = (uint32_t)(f->size % FRAME_SIZE);
    const uint64_t frame = tail ? pc_get(&f->pc, (uint32_t)(f->size / FRAME_SIZE)) : 0;
    if (!frame) return;
    memset((uint8_t*)P2V(frame) + tail, 0, FRAME_SIZE - tail);
    pmm_unref(frame);
}

static void set_size(file_t* f, uint64_t size) {
    f->size = size;
    if (f->vn) f->vn->size = size;
}

/* A part of one page. The lock is held, and the space is there. */
static int write_page(file_t* f, uint64_t at, const uint8_t* data, uint32_t n) {
    mount_t* m = f->m;
    const uint32_t index = (uint32_t)(at / FRAME_SIZE), skip = (uint32_t)(at % FRAME_SIZE);
    uint64_t frame = pc_get(&f->pc, index);
    if (!frame) {
        if (n == FRAME_SIZE || (uint64_t)index * FRAME_SIZE >= f->size) {
            frame = pc_new_frame();
            if (frame) {
                memset(P2V(frame), 0, FRAME_SIZE);
                pmm_ref(frame);
                if (pc_add(&f->pc, index, frame) != 0) {
                    pmm_unref(frame);
                    frame = 0;
                }
            }
        } else {
            int rc = fill(f, index, 1, &frame);
            if (rc != 0) return rc;
        }
    }
    if (frame) {
        memcpy((uint8_t*)P2V(frame) + skip, data, n);
        /* The pages of the cache can go at any moment, but not while we have a reference */
        const uint64_t again = pc_get(&f->pc, index);
        if (again) pmm_unref(again);
        if (again == frame) made_dirty(f, index);
        pmm_unref(frame);
        if (again == frame) return 0;
    }
    /* No memory for the cache: straight to the disk */
    const int64_t rc = mf_write(m->fs, m->sub, f->ino, at, data, n);
    return rc == n ? 0 : rc < 0 ? (int)rc : -EIO;
}

static int myfs_write(vnode_t* vn, uint64_t offset, const uint8_t* buf, uint32_t count) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    if (S_ISDIR(f->kind)) return -EISDIR;
    if (!S_ISREG(f->kind)) return -EINVAL;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    if (count == 0) return 0;
    if (offset >= MF_MAX_SIZE) return -EFBIG;
    if (count > MF_MAX_SIZE - offset) count = (uint32_t)(MF_MAX_SIZE - offset);
    uint32_t size = COPY_MAX, done = 0;
    uint8_t* copy = 0;
    if (!is_kernel_memory(buf) && !(copy = copy_buffer(count, &size))) return -ENOMEM;
    int rc = 0;
#if CONFIG_SHARE_FILE_PAGES
    vma_file_changed((uint32_t)f->ino);
#endif
    while (done < count && rc == 0) {
        uint32_t n = count - done < size ? count - done : size;
        if (copy) memcpy(copy, buf + done, n);
        const uint8_t* from = copy ? copy : buf + done;
        lock(m);
        /* mf_begin looks for the space and commits if that helps. The pages are the most that this can need. */
        rc = mf_begin(m->fs, m->sub, pages_for((offset + done) % FRAME_SIZE + n) + 1, 0);
        if (rc == 0 && offset + done > f->size) clear_tail(f);
        for (uint32_t part = 0; part < n && rc == 0;) {
            const uint64_t at = offset + done;
            uint32_t k = FRAME_SIZE - (uint32_t)(at % FRAME_SIZE);
            if (k > n - part) k = n - part;
            rc = write_page(f, at, from + part, k);
            if (rc != 0) break;
            if (at + k > f->size) set_size(f, at + k);
            part += k;
            done += k;
        }
        if (m->dirty_pages > m->dirty_limit) { /* whoever writes a lot waits for the disk here */
            const int wrc = write_back(m->fs);
            if (rc == 0 && wrc != -ENOMEM) rc = wrc;
        }
        unlock(m);
    }
    kfree(copy);
    return done ? (int)done : rc;
}

static int myfs_truncate(vnode_t* vn, uint64_t length) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    if (S_ISDIR(f->kind)) return -EISDIR;
    if (!S_ISREG(f->kind)) return -EINVAL;
#if CONFIG_SHARE_FILE_PAGES
    vma_file_changed((uint32_t)f->ino);
#endif
    lock(m);
    const uint64_t before = f->size;
    /* If this has to write and commit, then with the old size */
    int rc = length > MF_MAX_SIZE ? -EFBIG : mf_begin(m->fs, m->sub, 2, length < before);
    if (rc == 0) {
        if (length > before) clear_tail(f);
        set_size(f, length);
        rc = mf_truncate(m->fs, m->sub, f->ino, length);
        if (rc != 0) set_size(f, before);
    }
    if (rc == 0) {
        f->mtime = time_now();
        drop_pages(f, pages_for(length));
        clear_tail(f);
    }
    unlock(m);
    return rc;
}

/* A page of a shared mapping. Programs may write to it only while it is dirty: writing it back takes the right away. */
static int myfs_map_shared(vnode_t* vn, uint64_t offset, process_t* p, uint64_t va, uint64_t pte_flags, int write) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    const uint32_t index = (uint32_t)(offset / FRAME_SIZE);
    uint64_t frame = 0;
    int rc = 0;
    if (!S_ISREG(f->kind)) return -EINVAL;
    lock(m);
    if (offset >= f->size) rc = -EFAULT;
    if (rc == 0 && write) rc = mf_begin(m->fs, m->sub, 2, 0);
    if (rc == 0) {
        f->ahead = index == f->ahead_at ? (f->ahead ? f->ahead * 2 : 8) : 0;
        if (f->ahead > BATCH) f->ahead = BATCH;
        f->ahead_at = index + 1;
        rc = fill(f, index, f->ahead ? f->ahead : 1, &frame);
    }
    if (rc == 0) {
        const uint64_t flags = irq_save();
        const uint64_t again = pc_get(&f->pc, index); /* a frame outside the cache would be a private copy */
        if (again) pmm_unref(again);
        if (again != frame || !pmm_charge_cached(frame, p->agent_id)) {
            rc = -ENOMEM;
        } else {
            if (write) made_dirty(f, index);
            if (!pc_is_dirty(&f->pc, index)) pte_flags &= ~(uint64_t)PAGE_WRITE;
            vmm_unmap_user_page(&p->as, va);
            if (vmm_map_page(&p->as, va, frame, pte_flags) == 0) pmm_ref(frame);
            else rc = -ENOMEM;
        }
        irq_restore(flags);
        pmm_unref(frame);
    }
    if (rc == 0 && write && m->dirty_pages > m->dirty_limit) write_back(m->fs); /* the program faults again */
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

static int myfs_chown(vnode_t* vn, uint32_t uid, uint32_t gid) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    mf_inode_t i;
    i.uid = uid;
    i.gid = gid;
    lock(m);
    int rc = mf_setattr(m->fs, m->sub, f->ino, &i, (uid != 0xFFFFFFFFU ? MF_SET_UID : 0) | (gid != 0xFFFFFFFFU ? MF_SET_GID : 0));
    unlock(m);
    return rc;
}

static int myfs_utimens(vnode_t* vn, const struct timespec times[2]) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    mf_inode_t i;
    mf_time_t t[2];
    for (int k = 0; k < 2; k++) {
        t[k] = time_now();
        if (times[k].tv_nsec == UTIME_NOW) continue;
        t[k].sec = times[k].tv_sec;
        t[k].nsec = (uint32_t)times[k].tv_nsec;
    }
    i.atime = t[0];
    i.mtime = t[1];
    const uint32_t what = (times[0].tv_nsec != UTIME_OMIT ? MF_SET_ATIME : 0) | (times[1].tv_nsec != UTIME_OMIT ? MF_SET_MTIME : 0);
    if (!what) return 0;
    lock(m);
    int rc = mf_setattr(m->fs, m->sub, f->ino, &i, what);
    if (rc == 0 && (what & MF_SET_MTIME)) f->mtime = t[1]; /* writing back must not change it again */
    unlock(m);
    return rc;
}

static int myfs_getxattr(vnode_t* vn, const char* name, void* value, uint32_t size) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    lock(m);
    int rc = mf_getxattr(m->fs, m->sub, f->ino, name, value, size);
    unlock(m);
    return rc;
}

static int myfs_setxattr(vnode_t* vn, const char* name, const void* value, uint32_t size, int flags) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    lock(m);
    int rc = flags ? mf_getxattr(m->fs, m->sub, f->ino, name, 0, 0) : 0;
    if (flags & XATTR_CREATE) rc = rc >= 0 ? -EEXIST : rc == -ENODATA ? 0 : rc;
    if (rc >= 0) rc = value ? mf_setxattr(m->fs, m->sub, f->ino, name, value, size) : mf_removexattr(m->fs, m->sub, f->ino, name);
    unlock(m);
    return rc;
}

static int myfs_listxattr(vnode_t* vn, char* names, uint32_t size) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    char name[MF_NAME_MAX + 1];
    uint64_t pos = 0;
    uint32_t sum = 0;
    int rc;
    lock(m);
    while ((rc = mf_listxattr(m->fs, m->sub, f->ino, &pos, name)) == 1) {
        const uint32_t n = (uint32_t)strlen(name) + 1;
        if (size && sum + n > size) {
            rc = -ERANGE;
            break;
        }
        if (size) memcpy(names + sum, name, n);
        sum += n;
    }
    unlock(m);
    return rc < 0 ? rc : (int)sum;
}

static int myfs_statfs(vnode_t* vn, uint64_t blocks[3]) {
    mount_t* m = ((file_t*)vn->fs_data)->m;
    lock(m);
    /* What is freed comes back with the next commits, so it counts as free */
    const int64_t free = (int64_t)m->fs->super.free - (int64_t)m->fs->promised;
    blocks[0] = m->fs->super.blocks;
    blocks[1] = free > 0 ? (uint64_t)free : 0;
    blocks[2] = free > (int64_t)m->fs->reserve ? (uint64_t)free - m->fs->reserve : 0;
    unlock(m);
    return 0;
}

static int myfs_stat(vnode_t* vn, struct stat* st) {
    file_t* f = vn->fs_data;
    mount_t* m = f->m;
    mf_inode_t i;
    lock(m);
    int rc = mf_getattr(m->fs, m->sub, f->ino, &i);
    if (f->on_dirty) { /* the disk does not know yet */
        i.size = f->size;
        i.mtime = i.ctime = f->mtime;
        if (f->size > MF_INLINE_MAX && i.blocks < f->pc.dirty_count) i.blocks = f->pc.dirty_count;
    }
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

static int commit(mount_t* m);

static int get_info(mount_t* m, myfs_info_arg_t* a) {
    mf_subvol_item_t item;
    uint64_t id;
    lock(m);
    int rc = mf_sub_next(m->fs, a->id, &id, &item);
    mf_sub_t* s;
    if (rc == 0 && mf_sub_get(m->fs, id, &s) == 0) item = s->item; /* newer than what is in the tree */
    memset(a, 0, sizeof(*a));
    a->blocks = m->fs->super.blocks;
    a->free = m->fs->super.free;
    a->commit = m->fs->old[0].gen;
    a->errors = m->fs->bad_blocks;
    unlock(m);
    if (rc != 0) return rc;
    a->id = id;
    a->used = item.used;
    a->fresh = item.fresh;
    a->flags = item.flags;
    memcpy(a->name, item.name, item.name_len < sizeof(item.name) ? item.name_len : sizeof(item.name));
    return 0;
}

static int change_subvolumes(mount_t* m, myfs_snapshot_arg_t* a, int make) {
    uint64_t id, made;
    a->from[sizeof(a->from) - 1] = a->name[sizeof(a->name) - 1] = '\0';
    lock(m);
    int rc = commit(m); /* a snapshot has what was written until now */
    if (rc == 0) rc = mf_sub_find(m->fs, make ? a->from : a->name, &id);
    if (rc == 0 && make) rc = mf_snapshot(m->fs, id, a->name, a->flags & MF_SUB_READONLY, &made);
    else if (rc == 0) rc = id == m->sub->id ? -EBUSY : mf_sub_delete(m->fs, id);
    if (rc == 0) rc = commit(m);
    if (rc == 0 && !make) m->reaping = 1; /* the thread frees it, little by little */
    unlock(m);
    return rc;
}

static int myfs_ioctl(vnode_t* vn, unsigned long req, void* arg) {
    mount_t* m = ((file_t*)vn->fs_data)->m;
    union { myfs_info_arg_t info; myfs_scrub_arg_t scrub; myfs_trim_arg_t trim; myfs_snapshot_arg_t snapshot; mf_scrub_t core; } a;
    _Static_assert(sizeof(a.scrub) == sizeof(a.core), "the cursor of the scrub");
    const size_t size = req == MYFS_IOC_INFO ? sizeof(a.info) : req == MYFS_IOC_SCRUB ? sizeof(a.scrub) :
                        req == MYFS_IOC_TRIM ? sizeof(a.trim) : req == MYFS_IOC_SNAPSHOT || req == MYFS_IOC_DELETE ? sizeof(a.snapshot) : 0;
    const process_t* me = scheduler_current();
    if (!size) return -ENOTTY;
    if (me->agent_id > 0 && req != MYFS_IOC_INFO) return -EPERM;
    if (copy_from_user(&a, arg, size) != 0) return -EFAULT;
    int rc;
    if (req == MYFS_IOC_INFO) {
        rc = get_info(m, &a.info);
    } else if (req == MYFS_IOC_SNAPSHOT || req == MYFS_IOC_DELETE) {
        return change_subvolumes(m, &a.snapshot, req == MYFS_IOC_SNAPSHOT);
    } else {
        lock(m);
        rc = req == MYFS_IOC_SCRUB ? mf_scrub(m->fs, &a.core, 512) : mf_trim(m->fs, &a.trim.cursor, 8, &a.trim.blocks);
        unlock(m);
    }
    return rc >= 0 && copy_to_user(arg, &a, size) != 0 ? -EFAULT : rc;
}

static const struct fs_ops myfs_ops = {
    .lookup = myfs_lookup, .read = myfs_read, .write = myfs_write, .create = myfs_create, .mkdir = myfs_mkdir,
    .unlink = myfs_unlink, .rmdir = myfs_rmdir, .rename = myfs_rename, .readdir = myfs_readdir, .truncate = myfs_truncate,
    .stat = myfs_stat, .cleanup = myfs_cleanup, .symlink = myfs_symlink, .link = myfs_link, .chmod = myfs_chmod,
    .map_shared = myfs_map_shared, .chown = myfs_chown, .utimens = myfs_utimens, .statfs = myfs_statfs,
    .ioctl = myfs_ioctl, .getxattr = myfs_getxattr, .setxattr = myfs_setxattr, .listxattr = myfs_listxattr,
};

/* ---- mounting ------------------------------------------------------------ */

static int commit(mount_t* m) {
    m->committed = timer_get_ticks();
    const int rc = mf_commit(m->fs), last = stage_out(m); /* the second copy of the superblock */
    return rc != 0 ? rc : last;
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
            sweep(m);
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
    m->spare = kmalloc(FRAME_SIZE);
    if (!m->spare) {
        kfree(m);
        return -ENOMEM;
    }
    m->stage = pmm_plenty() ? kmalloc(BATCH * MF_BLOCK) : 0;
    m->dev = dev;
    m->dev_id = 0x20000 + __sync_fetch_and_add(&s_next_id, 1) % 0x10000;
    m->committed = timer_get_ticks();
    kmutex_init(&m->lock, "myfs");
    const mf_dev_t d = { m, dev->sectors / (MF_BLOCK / 512), dev_read, dev_write, dev_flush, dev_now, block_can_discard(dev) ? dev_discard : 0 };
    uint32_t flags = read_only ? MF_MOUNT_RO : 0;
    if (option(options, "rollback", name, sizeof(name)) == 0) flags |= MF_MOUNT_ROLLBACK;
    lock(m);
    int rc = mf_mount(&d, flags, &m->fs);
    if (rc == 0) {
        /* 1/64 of the free memory for nodes, and the same for changed ones; between 256 KB and 4 MB */
        uint64_t n = pmm_free_count() / 64;
        m->fs->user = m;
        m->fs->write_back = write_back;
        /* A tenth of the memory, between 1 and 64 MB */
        m->dirty_limit = (uint32_t)(pmm_total_count() / 10);
        if (m->dirty_limit < 256) m->dirty_limit = 256;
        if (m->dirty_limit > 16384) m->dirty_limit = 16384;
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
        kfree(m->stage);
        kfree(m->spare);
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
    for (uint32_t i = 0; i < FILE_BUCKETS; i++)
        for (const file_t* f = m->files[i]; f; f = f->next)
            if (f->refs && f->ino != MF_ROOT_INO) busy = 1;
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
    for (uint32_t i = 0; i < FILE_BUCKETS; i++)
        while (m->files[i]) {
            drop_pages(m->files[i], 0);
            free_file(m->files[i]);
        }
    mf_unmount(m->fs);
    unlock(m);
    kmutex_destroy(&m->lock);
    kfree(m->stage);
    kfree(m->spare);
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
    pagecache_init(unmap_page);
    return kthread_at_boot("myfs", commit_thread);
}
DRIVER_INIT_EARLY(myfs_init);
