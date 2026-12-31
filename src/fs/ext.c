/* ext2, ext3 and ext4: the VFS side. See ext.h for the design. */
#include "ext.h"
#include "io.h"

#define COPY_MAX 32768U

static const struct fs_ops ext_ops;

static void lock(ext_fs_t* fs) {
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock); /* a slow disk is no reason for a warning */
}

static void unlock(ext_fs_t* fs) {
    kmutex_unlock(&fs->lock);
}

/* Give the caller's reference on ei to a vnode */
static int to_vnode(ext_inode_t* ei, vnode_t** out) {
    uint64_t f = irq_save();
    vnode_t* vn = ei->vn;
    /* A count of -1 means that its cleanup is waiting for our lock */
    if (vn && vn->refcount > 0 && vn->refcount < 400) {
        vn->refcount++;
        irq_restore(f);
        ext_iput(ei); /* the vnode has its own reference */
        *out = vn;
        return 0;
    }
    irq_restore(f);
    vn = vnode_alloc(S_ISDIR(ei->raw.mode) ? VNODE_DIR : VNODE_FILE, &ext_ops, ei);
    if (!vn) {
        ext_iput(ei);
        return -ENFILE;
    }
    vn->size = S_ISDIR(ei->raw.mode) ? 0 : ei->size;
    ei->vn = vn;
    *out = vn;
    return 0;
}

static int check_name(const char* name) {
    size_t n = strlen(name);
    if (n == 0 || (n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.')) return -EINVAL;
    return n > NAME_MAX ? -ENAMETOOLONG : 0;
}

static int may_change(const ext_inode_t* ei) {
    if (ei->fs->ro) return -EROFS;
    return ei->raw.flags & (EXT_FL_IMMUTABLE | EXT_FL_APPEND) ? -EPERM : 0;
}

/* Common start of everything that adds a name: 0 if it can be added */
static int may_add(ext_inode_t* dir, const char* name) {
    ext_slot_t slot;
    int rc = check_name(name);
    if (rc != 0) return rc == -EINVAL ? -EEXIST : rc;
    rc = may_change(dir);
    if (rc != 0) return rc;
    if (!S_ISDIR(dir->raw.mode)) return -ENOTDIR;
    if (dir->raw.links == 0) return -ENOENT; /* removed while someone still uses it */
    rc = ext_dir_find(dir, name, &slot);
    return rc == 0 ? -EEXIST : rc == -ENOENT ? 0 : rc;
}

/* Remove one link after its entry is gone. The barrier keeps "entry without inode" off the disk. */
static int drop_link(ext_inode_t* ei) {
    int rc = ext_barrier(ei->fs);
    if (S_ISDIR(ei->raw.mode)) ei->raw.links = 0;
    else if (ei->raw.links) ei->raw.links--;
    ext_touch(ei, 0);
    int wrc = ext_iwrite(ei);
    return rc != 0 ? rc : wrc;
}

static int change_links(ext_inode_t* ei, int by) {
    ei->raw.links = (uint16_t)(ei->raw.links + by);
    ext_touch(ei, 0);
    return ext_iwrite(ei);
}

/* ---- names --------------------------------------------------------------- */

static int ext_lookup(vnode_t* vn, const char* name, vnode_t** out) {
    ext_inode_t *dir = vn->fs_data, *ei;
    ext_slot_t slot;
    if (!S_ISDIR(dir->raw.mode)) return -ENOTDIR;
    if (strlen(name) > NAME_MAX) return -ENAMETOOLONG;
    lock(dir->fs);
    int rc = ext_dir_find(dir, name, &slot);
    if (rc == 0) rc = ext_iget(dir->fs, slot.ino, &ei);
    if (rc == 0) rc = to_vnode(ei, out);
    unlock(dir->fs);
    return rc;
}

/* Make an inode and its name. text is the target of a symbolic link. */
static int make(vnode_t* vn, const char* name, uint32_t mode, const char* text, vnode_t** out) {
    ext_inode_t *dir = vn->fs_data, *ei;
    ext_fs_t* fs = dir->fs;
    int is_dir = S_ISDIR(mode);
    lock(fs);
    int rc = may_add(dir, name);
    if (rc == 0 && is_dir && dir->raw.links >= EXT_LINK_MAX) rc = -EMLINK;
    if (rc == 0) rc = ext_inew(dir, mode, &ei);
    if (rc != 0) goto out;
    if (is_dir) {
        rc = ext_dir_init(ei, dir->ino);
    } else if (text) {
        uint32_t len = (uint32_t)strlen(text);
        if (len < sizeof(ei->raw.block)) {
            memcpy((uint8_t*)&ei->raw + __builtin_offsetof(ext_raw_inode_t, block), text, len);
            ext_set_size(ei, len);
        } else {
            int n = ext_write_data(ei, 0, (const uint8_t*)text, len);
            rc = n < 0 ? n : (uint32_t)n < len ? -ENOSPC : 0;
        }
    }
    if (rc == 0) {
        ei->raw.links = is_dir ? 2 : 1;
        rc = ext_iwrite(ei);
    }
    if (rc == 0 && is_dir) rc = change_links(dir, 1); /* for ".." */
    if (rc == 0) {
        rc = ext_barrier(fs);
        if (rc == 0) rc = ext_dir_add(dir, name, ei->ino, mode);
        if (rc != 0 && is_dir) change_links(dir, -1);
    }
    if (rc != 0) {
        ext_slot_t slot;
        /* If the entry got through before the error, its inode has to stay */
        if (ext_dir_find(dir, name, &slot) == -ENOENT) ei->raw.links = 0;
        ext_iput(ei);
    } else if (out) {
        rc = to_vnode(ei, out);
    } else {
        ext_iput(ei);
    }
out:
    unlock(fs);
    return rc;
}

static int ext_create(vnode_t* dir, const char* name, vnode_t** out) {
    return make(dir, name, S_IFREG | 0644, 0, out);
}

static int ext_mkdir(vnode_t* dir, const char* name, vnode_t** out) {
    return make(dir, name, S_IFDIR | 0755, 0, out);
}

static int ext_symlink(vnode_t* dir, const char* name, const char* target) {
    if (!target[0]) return -ENOENT;
    if (strlen(target) > EXT_LINK_TEXT) return -ENAMETOOLONG;
    return make(dir, name, S_IFLNK | 0777, target, 0);
}

static int remove_name(vnode_t* vn, const char* name, int want_dir) {
    ext_inode_t *dir = vn->fs_data, *ei;
    ext_fs_t* fs = dir->fs;
    ext_slot_t slot;
    int rc = check_name(name);
    if (rc != 0) return rc;
    lock(fs);
    rc = may_change(dir);
    if (rc == 0) rc = ext_dir_find(dir, name, &slot);
    if (rc == 0) rc = ext_iget(fs, slot.ino, &ei);
    if (rc != 0) goto out;
    int is_dir = S_ISDIR(ei->raw.mode);
    rc = may_change(ei);
    if (rc == 0 && want_dir != is_dir) rc = is_dir ? -EISDIR : -ENOTDIR;
    if (rc == 0 && (ei->ino == EXT_ROOT_INO || ei == dir)) rc = -EBUSY;
    if (rc == 0 && is_dir) {
        int empty = ext_dir_is_empty(ei);
        rc = empty < 0 ? empty : empty ? 0 : -ENOTEMPTY;
    }
    if (rc == 0) rc = ext_dir_find(dir, name, &slot); /* the search for entries used the same buffer */
    if (rc == 0) rc = ext_dir_remove(dir, &slot);
    if (rc == 0) rc = drop_link(ei);
    if (rc == 0 && is_dir) rc = change_links(dir, -1);
    ext_iput(ei);
out:
    unlock(fs);
    return rc;
}

static int ext_unlink(vnode_t* dir, const char* name) {
    return remove_name(dir, name, 0);
}

static int ext_rmdir(vnode_t* dir, const char* name) {
    return remove_name(dir, name, 1);
}

static int ext_link(vnode_t* vn, const char* name, vnode_t* node) {
    if (node->ops != &ext_ops) return -EXDEV;
    ext_inode_t *dir = vn->fs_data, *ei = node->fs_data;
    ext_fs_t* fs = dir->fs;
    if (ei->fs != fs) return -EXDEV;
    lock(fs);
    int rc = may_add(dir, name);
    if (rc == 0) rc = may_change(ei);
    if (rc == 0 && S_ISDIR(ei->raw.mode)) rc = -EPERM;
    if (rc == 0 && ei->raw.links == 0) rc = -ENOENT;
    if (rc == 0 && ei->raw.links >= EXT_LINK_MAX) rc = -EMLINK;
    if (rc == 0) {
        rc = change_links(ei, 1); /* first: more links than names is harmless */
        if (rc == 0) rc = ext_barrier(fs);
        if (rc == 0) rc = ext_dir_add(dir, name, ei->ino, ei->raw.mode);
        ext_slot_t slot;
        if (rc != 0 && ext_dir_find(dir, name, &slot) == -ENOENT) change_links(ei, -1);
    }
    unlock(fs);
    return rc;
}

/* 0 if dir is neither ino nor below it. Bounded, because a damaged tree can have loops. */
static int check_not_below(ext_inode_t* dir, uint32_t ino) {
    ext_fs_t* fs = dir->fs;
    uint32_t at = dir->ino;
    for (int depth = 0; depth < 4096; depth++) {
        if (at == ino) return -EINVAL;
        if (at == EXT_ROOT_INO) return 0;
        ext_inode_t* ei;
        ext_slot_t up;
        int rc = ext_iget(fs, at, &ei);
        if (rc != 0) return rc;
        rc = S_ISDIR(ei->raw.mode) ? ext_dir_find(ei, "..", &up) : -EIO;
        ext_iput(ei);
        if (rc != 0) return rc == -ENOENT ? -EIO : rc;
        at = up.ino;
    }
    return ext_damaged(fs, "directory tree");
}

static int ext_rename(vnode_t* old_vn, const char* old_name, vnode_t* new_vn, const char* new_name) {
    if (new_vn->ops != &ext_ops) return -EXDEV;
    ext_inode_t *from = old_vn->fs_data, *to = new_vn->fs_data, *ei = 0, *victim = 0;
    ext_fs_t* fs = from->fs;
    if (to->fs != fs) return -EXDEV;
    ext_slot_t slot, target, up;
    int rc = check_name(old_name);
    if (rc == 0) rc = check_name(new_name);
    if (rc != 0) return rc;
    lock(fs);
    rc = may_change(from);
    if (rc == 0) rc = may_change(to);
    if (rc == 0 && to->raw.links == 0) rc = -ENOENT;
    if (rc == 0) rc = ext_dir_find(from, old_name, &slot);
    if (rc == 0) rc = ext_iget(fs, slot.ino, &ei);
    if (rc == 0) rc = may_change(ei);
    if (rc != 0) goto out;
    int is_dir = S_ISDIR(ei->raw.mode), moves = is_dir && from != to;
    if (ei->ino == EXT_ROOT_INO) rc = -EBUSY;
    if (rc == 0 && is_dir) rc = check_not_below(to, ei->ino);
    if (rc != 0) goto out;

    rc = ext_dir_find(to, new_name, &target);
    if (rc == 0) rc = ext_iget(fs, target.ino, &victim);
    else if (rc == -ENOENT) rc = 0;
    if (rc != 0) goto out;
    if (victim == ei) goto out; /* two names of one file: nothing to do */
    if (victim) {
        int victim_dir = S_ISDIR(victim->raw.mode);
        rc = may_change(victim);
        if (rc == 0 && victim->ino == EXT_ROOT_INO) rc = -EBUSY;
        if (rc == 0 && is_dir != victim_dir) rc = is_dir ? -ENOTDIR : -EISDIR;
        if (rc == 0 && victim_dir) {
            int empty = ext_dir_is_empty(victim);
            rc = empty < 0 ? empty : empty ? 0 : -ENOTEMPTY;
        }
        if (rc != 0) goto out;
    } else if (moves && to->raw.links >= EXT_LINK_MAX) {
        rc = -EMLINK;
        goto out;
    }
    if (moves) {
        rc = ext_dir_find(ei, "..", &up);
        if (rc != 0) goto out;
    }

    /* For a moment there are two names, so a file has one more link until the old name is gone */
    if (!is_dir) rc = change_links(ei, 1);
    if (rc == 0 && moves && !victim) rc = change_links(to, 1);
    if (rc != 0) goto out;
    rc = ext_barrier(fs);
    if (rc == 0) rc = victim ? ext_dir_point(to, &target, ei->ino, ei->raw.mode) : ext_dir_add(to, new_name, ei->ino, ei->raw.mode);
    if (rc != 0) {
        if (ext_dir_find(to, new_name, &target) == -ENOENT || target.ino != ei->ino) {
            if (!is_dir) change_links(ei, -1);
            if (moves && !victim) change_links(to, -1);
        }
        goto out;
    }
    rc = ext_barrier(fs);
    if (rc == 0 && moves) rc = ext_dir_point(ei, &up, to->ino, S_IFDIR);
    /* Search again: the new entry may have been put next to the old one */
    if (rc == 0) rc = ext_dir_find(from, old_name, &slot);
    if (rc == 0) rc = ext_dir_remove(from, &slot);
    if (rc == 0) rc = ext_barrier(fs);
    if (rc != 0) goto out;
    if (is_dir) ext_touch(ei, 0);
    rc = is_dir ? ext_iwrite(ei) : change_links(ei, -1);
    if (moves) change_links(from, -1);
    if (victim) {
        int r = drop_link(victim);
        if (rc == 0) rc = r;
        if (is_dir && !moves) change_links(to, -1); /* the replaced directory's ".." */
    }
out:
    if (victim) ext_iput(victim);
    if (ei) ext_iput(ei);
    unlock(fs);
    return rc;
}

static int ext_readdir(vnode_t* vn, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    ext_inode_t* dir = vn->fs_data;
    uint32_t next = 0;
    if (!S_ISDIR(dir->raw.mode)) return -ENOTDIR;
    lock(dir->fs);
    int rc = dir->raw.links ? ext_dir_next(dir, index, entry, &next) : 0;
    unlock(dir->fs);
    return rc == 1 ? (int)(next - index) : rc; /* the VFS adds this to the position */
}

/* ---- contents ------------------------------------------------------------ */

static int is_kernel_memory(const void* p) {
    return (uint64_t)p >= 0xFFFF800000000000ULL;
}

/* A buffer for one piece of a transfer from or to user memory, smaller if memory is short */
static uint8_t* copy_buffer(uint32_t count, uint32_t* size) {
    for (*size = count < COPY_MAX ? count : COPY_MAX;; *size /= 2) {
        uint8_t* p = kmalloc(*size);
        if (p || *size <= 1024) return p;
    }
}

static int ext_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    ext_inode_t* ei = vn->fs_data;
    ext_fs_t* fs = ei->fs;
    if (S_ISDIR(ei->raw.mode)) return -EISDIR;
    if (!S_ISREG(ei->raw.mode) && !S_ISLNK(ei->raw.mode)) return -ENXIO; /* device, pipe or socket */
    if (S_ISLNK(ei->raw.mode) && ei->size > EXT_LINK_TEXT) return -ENAMETOOLONG; /* the VFS would cut it */
    if (count > 0x7FFFFFFF) count = 0x7FFFFFFF;
    if (ei->too_large) return -EFBIG;
    if (count == 0 || offset >= ei->size) return 0;
    if (count > ei->size - offset) count = ei->size - offset;

    uint32_t size = COPY_MAX, done = 0;
    uint8_t* copy = is_kernel_memory(buf) ? 0 : copy_buffer(count, &size);
    if (!copy && !is_kernel_memory(buf)) return -ENOMEM;
    int rc = 0;
    while (done < count) {
        uint32_t n = count - done < size ? count - done : size;
        lock(fs);
        rc = ext_read_data(ei, offset + done, copy ? copy : buf + done, n);
        unlock(fs);
        if (rc <= 0) break;
        if (copy) memcpy(buf + done, copy, (uint32_t)rc);
        done += (uint32_t)rc;
    }
    kfree(copy);
    return done ? (int)done : rc;
}

static int ext_write(vnode_t* vn, uint64_t offset64, const uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, -EFBIG);
    ext_inode_t* ei = vn->fs_data;
    ext_fs_t* fs = ei->fs;
    if (fs->ro) return -EROFS;
    if (S_ISDIR(ei->raw.mode)) return -EISDIR;
    if (!S_ISREG(ei->raw.mode)) return -EINVAL;
    if ((ei->raw.flags & EXT_FL_IMMUTABLE) || ((ei->raw.flags & EXT_FL_APPEND) && offset != ei->size)) return -EPERM;
    if (count > 0x7FFFFFFF) count = 0x7FFFFFFF;
    if (count == 0) return 0;

    uint32_t size = COPY_MAX, done = 0;
    uint8_t* copy = is_kernel_memory(buf) ? 0 : copy_buffer(count, &size);
    if (!copy && !is_kernel_memory(buf)) return -ENOMEM;
    int rc = 0;
    while (done < count) {
        uint32_t n = count - done < size ? count - done : size;
        if (offset + done < offset) { /* past 4 GB */
            rc = -EFBIG;
            break;
        }
        if (copy) memcpy(copy, buf + done, n);
        lock(fs);
        rc = fs->ro ? -EROFS : ext_write_data(ei, offset + done, copy ? copy : buf + done, n);
        unlock(fs);
        if (rc <= 0) break;
        done += (uint32_t)rc;
    }
    kfree(copy);
    return done ? (int)done : rc;
}

static int ext_truncate(vnode_t* vn, uint64_t length64) {
    FS_POS32(length, length64, -EFBIG);
    ext_inode_t* ei = vn->fs_data;
    if (S_ISDIR(ei->raw.mode)) return -EISDIR;
    if (!S_ISREG(ei->raw.mode)) return -EINVAL;
    lock(ei->fs);
    int rc = may_change(ei);
    if (rc == 0) rc = ext_resize(ei, length);
    unlock(ei->fs);
    return rc;
}

static int ext_chmod(vnode_t* vn, uint32_t mode) {
    ext_inode_t* ei = vn->fs_data;
    lock(ei->fs);
    int rc = may_change(ei);
    if (rc == 0) {
        ei->raw.mode = (uint16_t)((ei->raw.mode & S_IFMT) | (mode & 07777));
        ext_touch(ei, 0);
        rc = ext_iwrite(ei);
    }
    unlock(ei->fs);
    return rc;
}

static int ext_stat(vnode_t* vn, struct stat* st) {
    ext_inode_t* ei = vn->fs_data;
    ext_fs_t* fs = ei->fs;
    memset(st, 0, sizeof(*st));
    lock(fs);
    st->st_dev = fs->dev_id;
    st->st_ino = ei->ino;
    st->st_mode = ei->raw.mode;
    st->st_nlink = ei->raw.links;
    st->st_size = ei->size;
    st->st_blksize = 4096;
    st->st_blocks = ei->raw.flags & EXT_FL_HUGE_FILE ? ei->raw.blocks * (fs->bs / 512) : ei->raw.blocks;
    st->st_atime = ei->raw.atime;
    st->st_mtime = ei->raw.mtime;
    st->st_ctime = ei->raw.ctime;
    unlock(fs);
    return 0;
}

static int ext_cleanup(vnode_t* vn) {
    ext_inode_t* ei = vn->fs_data;
    ext_fs_t* fs = ei->fs;
    lock(fs);
    if (ei->vn && ei->vn->refcount <= 0) ei->vn = 0; /* a newer vnode may have taken its place */
    ext_iput(ei);
    unlock(fs);
    return 0;
}

static const struct fs_ops ext_ops = {
    .lookup = ext_lookup, .read = ext_read, .write = ext_write, .create = ext_create, .mkdir = ext_mkdir,
    .unlink = ext_unlink, .rmdir = ext_rmdir, .rename = ext_rename, .readdir = ext_readdir, .truncate = ext_truncate,
    .stat = ext_stat, .cleanup = ext_cleanup, .symlink = ext_symlink, .link = ext_link, .chmod = ext_chmod,
};

/* ---- mounting ------------------------------------------------------------ */

static int mount_type(block_device_t* dev, int type, int read_only, void** state, vnode_t** root) {
    ext_fs_t* fs;
    ext_inode_t* ei;
    int rc = ext_open(dev, type, read_only, &fs);
    if (rc != 0) return rc;
    lock(fs);
    rc = ext_iget(fs, EXT_ROOT_INO, &ei);
    if (rc == 0 && !S_ISDIR(ei->raw.mode)) {
        ext_iput(ei);
        rc = -EINVAL;
    }
    if (rc == 0) rc = to_vnode(ei, root);
    unlock(fs);
    if (rc != 0) {
        ext_close(fs);
        return rc;
    }
    *state = fs;
    return 0;
}

static int ext_sync(void* state) {
    ext_fs_t* fs = state;
    lock(fs);
    int rc = 0;
    if (!fs->ro) {
        rc = ext_release_window(fs);
        int r = ext_write_super(fs);
        if (rc == 0) rc = r;
    }
    unlock(fs);
    int r = block_flush(fs->dev);
    return rc != 0 ? rc : r;
}

static int ext_unmount(void* state, vnode_t* root) {
    ext_fs_t* fs = state;
    lock(fs);
    int busy = root->refcount > 1;
    for (ext_inode_t* i = fs->inodes; i; i = i->next)
        if (i->ino != EXT_ROOT_INO) busy = 1;
    unlock(fs);
    if (busy) return -EBUSY;
    vnode_unref(root);
    ext_close(fs); /* an error was logged by the disk driver; the mount is gone either way */
    return 0;
}

#define EXT_TYPE(n, writes) \
    static int ext##n##_probe(block_device_t* dev) { return ext_probe_type(dev) == n; } \
    static int ext##n##_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) { \
        (void)options; \
        return mount_type(dev, n, read_only, state, root); \
    } \
    static filesystem_t ext##n##_filesystem = { \
        .name = "ext" #n, .needs_device = 1, .can_write = writes, .probe = ext##n##_probe, \
        .mount = ext##n##_mount, .sync = ext_sync, .unmount = ext_unmount, \
    }; \
    FILESYSTEM(ext##n##_filesystem)

EXT_TYPE(2, 1);
EXT_TYPE(3, 0); /* writing would need the journal */
EXT_TYPE(4, 0); /* and checksums and extents */
