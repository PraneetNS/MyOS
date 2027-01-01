#include "filesystem.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "errno.h"
#include <string.h>

extern filesystem_t* const __filesystems_start[];
extern filesystem_t* const __filesystems_end[];

#define MAX_FS_MOUNTS 12

typedef struct {
    int used;
    char path[64];
    filesystem_t* fs;
    void* state;
    vnode_t* root;
    block_device_t* dev;
    int loop;           /* the device was made for this mount */
} fs_mount_t;

static filesystem_t* s_types;
static fs_mount_t s_mounts[MAX_FS_MOUNTS];
static kmutex_t s_lock;

static int same(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

void filesystem_register(filesystem_t* fs) {
    filesystem_t** at = &s_types;
    while (*at) at = &(*at)->next;
    fs->next = 0;
    *at = fs;
}

filesystem_t* filesystem_at(int index) {
    filesystem_t* f = s_types;
    while (f && index-- > 0) f = f->next;
    return f;
}

void filesystem_init(void) {
    kmutex_init(&s_lock, "fs_mounts");
    for (filesystem_t* const* f = __filesystems_start; f < __filesystems_end; f++) filesystem_register(*f);
}

/* The device is claimed for the caller */
static int open_source(const char* source, int read_only, block_device_t** dev, int* loop) {
    *loop = 0;
    if (strncmp(source, "/dev/", 5) == 0) {
        *dev = block_get(source + 5);
        return *dev ? 0 : -ENODEV;
    }
    vnode_t* file;
    int rc = vfs_resolve_path(source, "/", &file);
    if (rc != 0) return rc;
    rc = loop_attach(file, read_only, dev);
    vnode_unref(file); /* the loop device holds its own reference */
    *loop = rc == 0;
    if (rc == 0) block_claim(*dev);
    return rc;
}

int filesystem_mount(const char* source, const char* target, const char* type, int read_only, const char* options) {
    if (!target || target[0] != '/' || target[1] == '\0' || strlen(target) >= sizeof(s_mounts[0].path)) return -EINVAL;
    vnode_t* dir;
    int rc = vfs_resolve_path(target, "/", &dir);
    if (rc != 0) return rc;
    int is_dir = dir->type == VNODE_DIR;
    vnode_unref(dir);
    if (!is_dir) return -ENOTDIR;

    filesystem_t* fs = 0;
    if (type && type[0] && !same(type, "auto")) {
        for (fs = s_types; fs && !same(fs->name, type); fs = fs->next) { }
        if (!fs) return -ENODEV;
    }

    kmutex_lock(&s_lock);
    kmutex_begin_long_op(&s_lock);
    fs_mount_t* m = 0;
    for (int i = 0; i < MAX_FS_MOUNTS; i++) {
        if (s_mounts[i].used && same(s_mounts[i].path, target)) { rc = -EBUSY; goto out; }
        if (!s_mounts[i].used && !m) m = &s_mounts[i];
    }
    if (!m) { rc = -ENOMEM; goto out; }
    memset(m, 0, sizeof(*m));

    if (!fs || fs->needs_device) {
        rc = source ? open_source(source, read_only, &m->dev, &m->loop) : -EINVAL;
        if (rc != 0) goto out;
        if (!fs) {
            for (fs = s_types; fs; fs = fs->next)
                if (fs->needs_device && fs->probe && fs->probe(m->dev) == 1) break;
            if (!fs) { rc = -EINVAL; goto drop; }
        }
    }
    if (!fs->can_write || (m->dev && m->dev->read_only)) read_only = 1;
    /* Two writers would corrupt each other */
    if (m->dev && m->dev->users > 1 && !read_only) { rc = -EBUSY; goto drop; }
    rc = fs->mount(m->dev, options ? options : "", read_only, &m->state, &m->root);
    if (rc == 0) {
        rc = vfs_mount_type(source ? source : fs->name, target, fs->name, m->root);
        if (rc != 0) fs->unmount(m->state, m->root);
        else vfs_set_mount_flags(target, read_only);
    }
    if (rc != 0) goto drop;
    m->fs = fs;
    strncpy(m->path, target, sizeof(m->path) - 1);
    m->used = 1;
    kprintf("[fs] %s on %s type %s%s\n", source ? source : "none", target, fs->name, read_only ? " (read-only)" : "");
    goto out;
drop:
    if (m->dev) block_release(m->dev);
    if (m->loop) block_unregister(m->dev);
out:
    kmutex_end_long_op(&s_lock);
    kmutex_unlock(&s_lock);
    return rc;
}

int filesystem_mount_root(block_device_t* dev, const char* type, const char* options) {
    fs_mount_t* m = &s_mounts[0];
    char source[24] = "/dev/";
    filesystem_t* fs = s_types;
    while (fs && !same(fs->name, type)) fs = fs->next;
    if (!fs || m->used) return -EINVAL;
    strncpy(source + 5, dev->name, sizeof(source) - 6);
    int rc = block_claim(dev);
    if (rc != 0) return rc;
    rc = fs->mount(dev, options, dev->read_only, &m->state, &m->root);
    if (rc == 0) {
        rc = vfs_mount_type(source, "/", fs->name, m->root);
        if (rc != 0) fs->unmount(m->state, m->root);
    }
    if (rc != 0) {
        block_release(dev);
        return rc;
    }
    if (dev->read_only) vfs_set_mount_flags("/", 1);
    m->dev = dev;
    m->fs = fs;
    m->path[0] = '/';
    m->path[1] = '\0';
    m->used = 1;
    kprintf("[ok] Mounted %s on %s at /%s\n", type, source, dev->read_only ? " (read-only)" : "");
    return 0;
}

int filesystem_unmount(const char* target) {
    int rc = -EINVAL;
    kmutex_lock(&s_lock);
    kmutex_begin_long_op(&s_lock);
    for (int i = 0; i < MAX_FS_MOUNTS; i++) {
        fs_mount_t* m = &s_mounts[i];
        if (!m->used || !same(m->path, target)) continue;
        rc = vfs_detach_mount(target); /* -EBUSY while files are open or it is a working directory */
        if (rc != 0) break;
        if (m->fs->sync) m->fs->sync(m->state);
        rc = m->fs->unmount(m->state, m->root);
        if (rc != 0) {
            vfs_mount_type(m->dev ? m->dev->name : m->fs->name, m->path, m->fs->name, m->root);
            break;
        }
        if (m->dev) {
            block_flush(m->dev);
            block_release(m->dev);
            if (m->loop) block_unregister(m->dev);
        }
        m->used = 0;
        break;
    }
    kmutex_end_long_op(&s_lock);
    kmutex_unlock(&s_lock);
    return rc;
}

int filesystem_sync_all(void) {
    int rc = 0;
    kmutex_lock(&s_lock);
    kmutex_begin_long_op(&s_lock);
    for (int i = 0; i < MAX_FS_MOUNTS; i++)
        if (s_mounts[i].used && s_mounts[i].fs->sync) {
            int r = s_mounts[i].fs->sync(s_mounts[i].state);
            if (r != 0) rc = r;
        }
    kmutex_end_long_op(&s_lock);
    kmutex_unlock(&s_lock);
    int r = block_flush_all();
    return rc ? rc : r;
}
