/*
 * cramfs - the older compressed read-only file system for small images (up to 256 MB).
 *
 * An inode has 12 bytes and stands in the directory, followed by the name:
 *   mode:16 uid:16 | size:24 gid:8 | name length:6 offset:26   (both in units of 4 bytes)
 * A file is a table of the end positions of its 4 KB blocks, then the blocks, each one a
 * zlib stream; an empty one is a hole. There are no times and no link counts.
 */
#include "driver.h"
#include "filesystem.h"
#include "inflate.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "errno.h"
#include <string.h>

#define PAGE       4096U
#define MAX_PACKED (2 * PAGE)

enum { FLAG_WRONG_SIGNATURE = 0x200, KNOWN_FLAGS = 0x7FF /* the others matter only to mkcramfs */ };

typedef struct {
    block_device_t* dev;
    uint32_t base;          /* the image can start at byte 512, after a boot sector */
    uint32_t size;
    int live;
    kmutex_t lock;          /* guards what follows */
    uint32_t page_at;       /* position of the packed data of `page`, 0: none */
    uint32_t page_len;
    uint8_t page[PAGE];
    uint8_t packed[MAX_PACKED];
    inflate_t z;
} cramfs_t;

typedef struct {
    cramfs_t* fs;
    uint32_t ino, mode, size, offset;
} crnode_t;

static const struct fs_ops cram_ops;

static uint32_t le32(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int read_at(cramfs_t* fs, uint32_t off, void* buf, uint32_t len) {
    if (off > fs->size || len > fs->size - off) return -EIO;
    return block_read(fs->dev, (uint64_t)fs->base + off, buf, len);
}

/* Decode an inode at a position. Returns the length of its name. */
static int parse_inode(cramfs_t* fs, uint32_t at, crnode_t* n) {
    uint8_t b[12];
    int rc = read_at(fs, at, b, sizeof(b));
    if (rc != 0) return rc;
    n->fs = fs;
    n->ino = at;
    n->mode = le32(b) & 0xFFFF;
    n->size = le32(b + 4) & 0xFFFFFF;
    n->offset = (le32(b + 8) >> 6) * 4;
    return (int)((le32(b + 8) & 63) * 4);
}

/* Read the entry at *pos of a directory and advance. 1, 0 at the end, or -errno. */
static int next_entry(const crnode_t* d, uint32_t* pos, crnode_t* n, char* name) {
    while (*pos < d->size) {
        uint32_t at = d->offset + *pos;
        int len = parse_inode(d->fs, at, n);
        if (len < 0) return len;
        if (len == 0 || 12U + (uint32_t)len > d->size - *pos) return -EIO;
        int rc = read_at(d->fs, at + 12, name, (uint32_t)len);
        if (rc != 0) return rc;
        *pos += 12 + (uint32_t)len;
        name[len] = '\0'; /* at most 252 bytes, padded with zeros */
        int usable = name[0] && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
        for (const char* p = name; *p; p++) if (*p == '/') usable = 0;
        if (usable) return 1;
    }
    return 0;
}

static int make_vnode(const crnode_t* from, vnode_t** out) {
    if (!S_ISDIR(from->mode) && !S_ISREG(from->mode) && !S_ISLNK(from->mode)) return -ENXIO;
    crnode_t* n = kmalloc(sizeof(*n));
    if (!n) return -ENOMEM;
    *n = *from;
    vnode_t* vn = vnode_alloc(S_ISDIR(n->mode) ? VNODE_DIR : VNODE_FILE, &cram_ops, n);
    if (!vn) {
        kfree(n);
        return -ENFILE;
    }
    vn->size = S_ISDIR(n->mode) ? 0 : n->size;
    __sync_fetch_and_add(&n->fs->live, 1);
    *out = vn;
    return 0;
}

static int cram_lookup(vnode_t* dir, const char* want, vnode_t** out) {
    crnode_t *d = dir->fs_data, n;
    char name[256];
    if (!S_ISDIR(d->mode)) return -ENOTDIR;
    uint32_t pos = 0;
    int rc;
    while ((rc = next_entry(d, &pos, &n, name)) == 1)
        if (strcmp(name, want) == 0) return make_vnode(&n, out);
    return rc < 0 ? rc : -ENOENT;
}

/* The index is the byte position in the directory plus 2 */
static int cram_readdir(vnode_t* dir, uint64_t index64, struct dirent* e) {
    FS_POS32(index, index64, 0);
    crnode_t *d = dir->fs_data, n;
    if (!S_ISDIR(d->mode)) return -ENOTDIR;
    if (index < 2) {
        e->d_name[0] = '.';
        e->d_name[1] = index ? '.' : '\0';
        e->d_name[2] = '\0';
        e->d_ino = d->ino;
        e->d_type = 2;
        e->d_size = 0;
        return 1;
    }
    uint32_t pos = index - 2;
    if (pos % 4) return -EINVAL;
    int rc = next_entry(d, &pos, &n, e->d_name);
    if (rc != 1) return rc;
    e->d_ino = n.ino;
    e->d_type = S_ISDIR(n.mode) ? 2 : 1;
    e->d_size = S_ISDIR(n.mode) ? 0 : n.size;
    return (int)(pos + 2 - index);
}

/* Unpack block number b of a file into fs->page. The lock is held. */
static int load_page(const crnode_t* n, uint32_t b) {
    cramfs_t* fs = n->fs;
    uint32_t blocks = (n->size + PAGE - 1) / PAGE, want = n->size - b * PAGE;
    uint8_t v[8];
    if (want > PAGE) want = PAGE;
    /* A block starts where the one before ends, the first one behind the table */
    int rc = b ? read_at(fs, n->offset + (b - 1) * 4, v, 8) : read_at(fs, n->offset, v + 4, 4);
    if (rc != 0) return rc;
    uint32_t start = b ? le32(v) : n->offset + blocks * 4, end = le32(v + 4);
    if (end < start || end - start > MAX_PACKED) return -EIO;
    if (end == start) { /* a hole */
        fs->page_at = 0;
        memset(fs->page, 0, want);
        return 0;
    }
    if (fs->page_at != start) {
        fs->page_at = 0;
        rc = read_at(fs, start, fs->packed, end - start);
        if (rc != 0) return rc;
        fs->z.next = fs->packed;
        fs->z.avail = end - start;
        fs->z.refill = 0;
        rc = zlib_inflate(&fs->z, fs->page, PAGE);
        if (rc < 0) return rc;
        fs->page_len = (uint32_t)rc;
        fs->page_at = start;
    }
    return fs->page_len == want ? 0 : -EIO;
}

static int cram_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    crnode_t* n = vn->fs_data;
    cramfs_t* fs = n->fs;
    if (S_ISDIR(n->mode)) return -EISDIR;
    if (offset >= n->size) return 0;
    if (count > n->size - offset) count = n->size - offset;
    uint32_t done = 0;
    int rc = 0;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    while (done < count) {
        uint32_t at = (offset + done) % PAGE, len = PAGE - at;
        if (len > count - done) len = count - done;
        rc = load_page(n, (offset + done) / PAGE);
        if (rc != 0) break;
        memcpy(buf + done, fs->page + at, len);
        done += len;
    }
    kmutex_unlock(&fs->lock);
    return done ? (int)done : rc;
}

static int cram_stat(vnode_t* vn, struct stat* st) {
    crnode_t* n = vn->fs_data;
    memset(st, 0, sizeof(*st));
    st->st_ino = n->ino;
    st->st_mode = n->mode;
    st->st_nlink = 1;
    st->st_size = n->size;
    st->st_blksize = PAGE;
    st->st_blocks = (n->size + 511) / 512;
    return 0;
}

static int cram_cleanup(vnode_t* vn) {
    crnode_t* n = vn->fs_data;
    __sync_fetch_and_sub(&n->fs->live, 1);
    kfree(n);
    return 0;
}

static const struct fs_ops cram_ops = {
    .lookup = cram_lookup, .read = cram_read, .readdir = cram_readdir, .stat = cram_stat, .cleanup = cram_cleanup,
};

/* The position of the superblock, or a negative number */
static int find_super(block_device_t* dev) {
    uint8_t b[4];
    for (int at = 0; at <= 512; at += 512)
        if (block_read(dev, (uint64_t)at, b, 4) == 0 && le32(b) == 0x28CD3D45U) return at;
    return -EINVAL;
}

static int cram_probe(block_device_t* dev) { return find_super(dev) >= 0; }

static int cram_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    (void)options; (void)read_only;
    uint8_t b[76];
    int at = find_super(dev);
    if (at < 0) return at;
    int rc = block_read(dev, (uint64_t)at, b, sizeof(b));
    if (rc != 0) return rc;
    uint32_t flags = le32(b + 8);
    if (memcmp(b + 16, "Compressed ROMFS", 16) != 0 || (flags & FLAG_WRONG_SIGNATURE)) return -EINVAL;
    if (flags & ~(uint32_t)KNOWN_FLAGS) {
        kprintf("[cramfs] features %x are not supported\n", flags & ~(uint32_t)KNOWN_FLAGS);
        return -EOPNOTSUPP;
    }
    cramfs_t* fs = kmalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(*fs));
    fs->dev = dev;
    fs->base = (uint32_t)at;
    kmutex_init(&fs->lock, "cramfs");
    /* Version 1 did not have the size */
    uint64_t room = dev->sectors * 512 - (uint32_t)at;
    fs->size = flags & 1 ? le32(b + 4) : room < (1U << 28) ? (uint32_t)room : 1U << 28;
    rc = -EINVAL;
    crnode_t n;
    if (fs->size < sizeof(b) || fs->size > room || parse_inode(fs, 64, &n) < 0 || !S_ISDIR(n.mode)) goto fail;
    rc = make_vnode(&n, root);
    if (rc != 0) goto fail;
    *state = fs;
    return 0;
fail:
    kmutex_destroy(&fs->lock);
    kfree(fs);
    return rc;
}

static int cram_unmount(void* state, vnode_t* root) {
    cramfs_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    kmutex_destroy(&fs->lock);
    kfree(fs);
    return 0;
}

static filesystem_t cram_filesystem = {
    .name = "cramfs", .needs_device = 1, .can_write = 0,
    .probe = cram_probe, .mount = cram_mount, .unmount = cram_unmount,
};
FILESYSTEM(cram_filesystem);
