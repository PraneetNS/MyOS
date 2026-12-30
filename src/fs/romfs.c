/*
 * romfs - the small read-only file system of Linux (genromfs).
 * Also the reference example for file system drivers, see filesystem.h.
 *
 * All numbers are big-endian. A file header is 16-byte aligned:
 *   next header offset | type in the low 4 bits, info, size, checksum, name, data
 */
#include "driver.h"
#include "filesystem.h"
#include "kheap.h"
#include "errno.h"
#include <string.h>

enum { R_HARDLINK = 0, R_DIR = 1, R_FILE = 2, R_SYMLINK = 3 };

typedef struct {
    block_device_t* dev;
    uint32_t size;
    int live;            /* vnodes in use, the root included */
} romfs_t;

typedef struct {
    romfs_t* fs;
    uint32_t header;     /* offset of this file's header */
    uint32_t info;       /* directory: first entry */
    uint32_t data;       /* offset of the contents */
    uint32_t size;
    int type;
} romnode_t;

static const struct fs_ops romfs_ops;

static uint32_t be32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int read_at(romfs_t* fs, uint32_t off, void* buf, uint32_t len) {
    if (off > fs->size || len > fs->size - off) return -EIO;
    return block_read(fs->dev, off, buf, len);
}

/* Read the header at off. name holds at least NAME_MAX + 1 bytes. */
static int read_header(romfs_t* fs, uint32_t off, uint32_t* next, romnode_t* n, char* name) {
    uint8_t h[16];
    int rc = read_at(fs, off, h, sizeof(h));
    if (rc != 0) return rc;
    uint32_t len = 0;
    for (;; len++) {
        if (len > NAME_MAX) return -EIO;
        rc = read_at(fs, off + 16 + len, &name[len], 1);
        if (rc != 0) return rc;
        if (name[len] == '\0') break;
    }
    *next = be32(h) & ~15u;
    n->fs = fs;
    n->header = off;
    n->type = be32(h) & 7;
    n->info = be32(h + 4) & ~15u;
    n->size = be32(h + 8);
    n->data = off + 16 + ((len + 16) & ~15u);
    if ((n->type == R_FILE || n->type == R_SYMLINK) && (n->data > fs->size || n->size > fs->size - n->data)) return -EIO;
    return 0;
}

static int make_vnode(const romnode_t* from, vnode_t** out) {
    romnode_t* n = kmalloc(sizeof(*n));
    if (!n) return -ENOMEM;
    *n = *from;
    vnode_t* vn = vnode_alloc(n->type == R_DIR ? VNODE_DIR : VNODE_FILE, &romfs_ops, n);
    if (!vn) {
        kfree(n);
        return -ENFILE;
    }
    vn->size = n->type == R_DIR ? 0 : n->size;
    __sync_fetch_and_add(&n->fs->live, 1);
    *out = vn;
    return 0;
}

static int romfs_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    romnode_t* d = dir->fs_data;
    if (d->type != R_DIR) return -ENOTDIR;
    char* found = kmalloc(NAME_MAX + 1);
    if (!found) return -ENOMEM;
    int rc = -ENOENT;
    uint32_t at = d->info, next;
    /* The header count bounds the walk, so a looped chain ends */
    for (uint32_t steps = d->fs->size / 16; at != 0 && steps > 0; steps--, at = next) {
        romnode_t n;
        rc = read_header(d->fs, at, &next, &n, found);
        if (rc != 0) break;
        rc = -ENOENT;
        if (strcmp(found, name) != 0) continue;
        if (n.type == R_HARDLINK) { /* one hop: genromfs never chains them */
            uint32_t skip;
            rc = read_header(d->fs, n.info, &skip, &n, found);
            if (rc != 0) break;
        }
        rc = n.type >= R_DIR && n.type <= R_SYMLINK ? make_vnode(&n, out) : -ENXIO;
        break;
    }
    kfree(found);
    return rc;
}

static int romfs_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    romnode_t* n = vn->fs_data;
    if (n->type == R_DIR) return -EISDIR;
    if (offset >= n->size) return 0;
    if (count > n->size - offset) count = n->size - offset;
    int rc = read_at(n->fs, n->data + offset, buf, count);
    return rc != 0 ? rc : (int)count;
}

static int romfs_readdir(vnode_t* dir, uint64_t index64, struct dirent* e) {
    FS_POS32(index, index64, 0);
    romnode_t* d = dir->fs_data;
    if (d->type != R_DIR) return -ENOTDIR;
    uint32_t at = d->info, next;
    for (uint32_t steps = d->fs->size / 16; at != 0 && steps > 0; steps--, at = next) {
        romnode_t n;
        int rc = read_header(d->fs, at, &next, &n, e->d_name);
        if (rc != 0) return rc;
        if (index-- != 0) continue;
        e->d_ino = n.header;
        e->d_type = n.type == R_DIR ? 2 : 1;
        e->d_size = n.type == R_DIR ? 0 : n.size;
        return 1;
    }
    return 0;
}

static int romfs_stat(vnode_t* vn, struct stat* st) {
    romnode_t* n = vn->fs_data;
    memset(st, 0, sizeof(*st));
    st->st_ino = n->header;
    st->st_mode = n->type == R_DIR ? S_IFDIR | 0555 : n->type == R_SYMLINK ? S_IFLNK | 0777 : S_IFREG | 0555;
    st->st_nlink = 1;
    st->st_size = vn->size;
    st->st_blksize = 1024;
    st->st_blocks = (vn->size + 511) / 512;
    return 0;
}

static int romfs_cleanup(vnode_t* vn) {
    romnode_t* n = vn->fs_data;
    __sync_fetch_and_sub(&n->fs->live, 1);
    kfree(n);
    return 0;
}

static const struct fs_ops romfs_ops = {
    .lookup = romfs_lookup, .read = romfs_read, .readdir = romfs_readdir, .stat = romfs_stat, .cleanup = romfs_cleanup,
};

static int romfs_probe(block_device_t* dev) {
    char magic[8];
    return block_read(dev, 0, magic, 8) == 0 && memcmp(magic, "-rom1fs-", 8) == 0;
}

static int romfs_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    (void)options; (void)read_only;
    if (!romfs_probe(dev)) return -EINVAL;
    uint8_t h[16];
    int rc = block_read(dev, 0, h, 16);
    if (rc != 0) return rc;
    romfs_t* fs = kmalloc(sizeof(*fs));
    char* name = kmalloc(NAME_MAX + 1);
    if (!fs || !name) { rc = -ENOMEM; goto fail; }
    fs->dev = dev;
    fs->size = be32(h + 8);
    fs->live = 0;
    rc = -EINVAL;
    if (fs->size < 32 || fs->size > dev->sectors * 512) goto fail;
    uint32_t len = 0;
    char c = 1;
    while (c && len <= NAME_MAX) { /* volume name */
        rc = read_at(fs, 16 + len++, &c, 1);
        if (rc != 0) goto fail;
    }
    romnode_t n = { .fs = fs, .header = 0, .info = 16 + ((len + 15) & ~15u), .type = R_DIR };
    rc = make_vnode(&n, root);
    if (rc != 0) goto fail;
    kfree(name);
    *state = fs;
    return 0;
fail:
    kfree(name);
    kfree(fs);
    return rc;
}

static int romfs_unmount(void* state, vnode_t* root) {
    romfs_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    kfree(fs);
    return 0;
}

static filesystem_t romfs_filesystem = {
    .name = "romfs", .needs_device = 1, .can_write = 0,
    .probe = romfs_probe, .mount = romfs_mount, .unmount = romfs_unmount,
};
FILESYSTEM(romfs_filesystem);
