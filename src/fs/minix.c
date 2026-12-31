/*
 * minix - the Minix file system, versions 1 to 3, read-only.
 *
 * Block 0 is unused, the superblock is at byte 1024. Then come the inode bitmap, the zone
 * bitmap, the inode table and the data. An inode lists 7 zones, then one single, one double
 * and (from version 2) one triple indirect zone. Zone 0 is a hole.
 */
#include "driver.h"
#include "filesystem.h"
#include "kheap.h"
#include "errno.h"
#include <string.h>

typedef struct {
    block_device_t* dev;
    int version;
    uint32_t block;         /* size of a block, which is also a zone */
    uint32_t inodes, zones, first_zone;
    uint64_t table;         /* byte position of the inodes */
    uint32_t entry, name;   /* size of a directory entry, and of the number at its start */
    int live;
} minix_t;

typedef struct {
    minix_t* fs;
    uint32_t ino, mode, nlink, size, mtime;
    uint32_t zone[10];
    uint32_t hint;          /* directory entry given last */
} mxnode_t;

static const struct fs_ops minix_ops;

static uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t* p) { return le16(p) | le16(p + 2) << 16; }

/* The zone with block number b of a file; 0 is a hole */
static int find_zone(const mxnode_t* n, uint32_t b, uint32_t* out) {
    minix_t* fs = n->fs;
    uint32_t width = fs->version == 1 ? 2 : 4, per = fs->block / width;
    uint32_t zone;
    int depth = 0;
    if (b < 7) {
        zone = n->zone[b];
    } else {
        uint64_t span = 1, left = b - 7;
        do {
            if (++depth > (fs->version == 1 ? 2 : 3)) return -EIO;
            if (depth > 1) left -= span;
            span *= per;
        } while (left >= span);
        zone = n->zone[6 + depth];
        b = (uint32_t)left;
    }
    while (zone != 0) {
        if (zone < fs->first_zone || zone >= fs->zones) return -EIO;
        if (depth == 0) break;
        uint32_t span = 1;
        for (int i = 1; i < depth; i++) span *= per;
        uint8_t v[4];
        int rc = block_read(fs->dev, (uint64_t)zone * fs->block + (uint64_t)(b / span) * width, v, width);
        if (rc != 0) return rc;
        zone = width == 2 ? le16(v) : le32(v);
        b %= span;
        depth--;
    }
    *out = zone;
    return 0;
}

static int read_node(const mxnode_t* n, uint32_t offset, uint8_t* buf, uint32_t count) {
    minix_t* fs = n->fs;
    if (offset >= n->size) return 0;
    if (count > n->size - offset) count = n->size - offset;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    for (uint32_t done = 0; done < count;) {
        uint32_t at = (offset + done) % fs->block, len = fs->block - at, zone;
        if (len > count - done) len = count - done;
        int rc = find_zone(n, (offset + done) / fs->block, &zone);
        if (rc == 0 && zone == 0) memset(buf + done, 0, len);
        else if (rc == 0) rc = block_read(fs->dev, (uint64_t)zone * fs->block + at, buf + done, len);
        if (rc != 0) return done ? (int)done : rc;
        done += len;
    }
    return (int)count;
}

static int load_inode(minix_t* fs, uint32_t ino, vnode_t** out) {
    uint8_t b[64];
    uint32_t size = fs->version == 1 ? 32 : 64;
    if (ino == 0 || ino > fs->inodes) return -EIO;
    int rc = block_read(fs->dev, fs->table + (uint64_t)(ino - 1) * size, b, size);
    if (rc != 0) return rc;
    uint32_t mode = le16(b);
    if (!S_ISDIR(mode) && !S_ISREG(mode) && !S_ISLNK(mode)) return mode == 0 ? -EIO : -ENXIO;
    mxnode_t* n = kmalloc(sizeof(*n));
    if (!n) return -ENOMEM;
    memset(n, 0, sizeof(*n));
    n->fs = fs;
    n->ino = ino;
    n->mode = mode;
    if (fs->version == 1) {
        n->size = le32(b + 4);
        n->mtime = le32(b + 8);
        n->nlink = b[13];
        for (int i = 0; i < 9; i++) n->zone[i] = le16(b + 14 + i * 2);
    } else {
        n->nlink = le16(b + 2);
        n->size = le32(b + 8);
        n->mtime = le32(b + 16);
        for (int i = 0; i < 10; i++) n->zone[i] = le32(b + 24 + i * 4);
    }
    vnode_t* vn = vnode_alloc(S_ISDIR(mode) ? VNODE_DIR : VNODE_FILE, &minix_ops, n);
    if (!vn) {
        kfree(n);
        return -ENFILE;
    }
    vn->size = S_ISDIR(mode) ? 0 : n->size;
    __sync_fetch_and_add(&fs->live, 1);
    *out = vn;
    return 0;
}

/* Read entry i. 1 if it is in use, 2 if not, 0 at the end, or -errno. name: 61 bytes */
static int read_entry(const mxnode_t* d, uint32_t i, uint32_t* ino, char* name) {
    minix_t* fs = d->fs;
    uint8_t e[64];
    uint64_t at = (uint64_t)i * fs->entry;
    if (at + fs->entry > d->size) return 0;
    int rc = read_node(d, (uint32_t)at, e, fs->entry);
    if (rc != (int)fs->entry) return rc < 0 ? rc : -EIO;
    *ino = fs->name == 2 ? le16(e) : le32(e);
    uint32_t len = 0;
    while (len < fs->entry - fs->name && e[fs->name + len]) {
        name[len] = (char)e[fs->name + len];
        if (name[len++] == '/') return 2;
    }
    name[len] = '\0';
    return *ino != 0 && len > 0 && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 ? 1 : 2;
}

static int minix_lookup(vnode_t* dir, const char* want, vnode_t** out) {
    mxnode_t* d = dir->fs_data;
    uint32_t ino, start = d->hint, i = start;
    char name[61];
    if (!S_ISDIR(d->mode)) return -ENOTDIR;
    /* getdents looks up what readdir just gave, so start there and wrap around */
    for (int wrapped = start == 0;; i++) {
        if (wrapped && start && i == start) return -ENOENT;
        int rc = read_entry(d, i, &ino, name);
        if (rc < 0) return rc;
        if (rc == 1 && strcmp(name, want) == 0) return load_inode(d->fs, ino, out);
        if (rc == 0) {
            if (wrapped) return -ENOENT;
            wrapped = 1;
            i = ~0U; /* goes on at 0 */
        }
    }
}

static int minix_readdir(vnode_t* dir, uint64_t index64, struct dirent* e) {
    FS_POS32(index, index64, 0);
    mxnode_t* d = dir->fs_data;
    minix_t* fs = d->fs;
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
    for (uint32_t i = index - 2;; i++) {
        uint32_t ino;
        int rc = read_entry(d, i, &ino, e->d_name);
        if (rc <= 0) return rc;
        if (rc == 2) continue;
        uint8_t mode[2] = { 0, 0 }; /* the type is only in the inode */
        if (ino <= fs->inodes) rc = block_read(fs->dev, fs->table + (uint64_t)(ino - 1) * (fs->version == 1 ? 32 : 64), mode, 2);
        if (rc < 0) return rc;
        e->d_ino = ino;
        e->d_type = S_ISDIR(le16(mode)) ? 2 : 1;
        e->d_size = 0;
        d->hint = i;
        return (int)(i - (index - 2) + 1);
    }
}

static int minix_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    mxnode_t* n = vn->fs_data;
    return S_ISDIR(n->mode) ? -EISDIR : read_node(n, offset, buf, count);
}

static int minix_stat(vnode_t* vn, struct stat* st) {
    mxnode_t* n = vn->fs_data;
    memset(st, 0, sizeof(*st));
    st->st_ino = n->ino;
    st->st_mode = n->mode;
    st->st_nlink = n->nlink;
    st->st_size = n->size;
    st->st_blksize = n->fs->block;
    st->st_blocks = (uint32_t)(((uint64_t)n->size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = n->mtime;
    return 0;
}

static int minix_cleanup(vnode_t* vn) {
    mxnode_t* n = vn->fs_data;
    __sync_fetch_and_sub(&n->fs->live, 1);
    kfree(n);
    return 0;
}

static const struct fs_ops minix_ops = {
    .lookup = minix_lookup, .read = minix_read, .readdir = minix_readdir, .stat = minix_stat, .cleanup = minix_cleanup,
};

/* Fill in fs from the superblock */
static int read_super(block_device_t* dev, minix_t* fs) {
    uint8_t b[32];
    uint32_t imap, zmap, log;
    int rc = block_read(dev, 1024, b, sizeof(b));
    if (rc != 0) return rc;
    memset(fs, 0, sizeof(*fs));
    fs->dev = dev;
    fs->name = 2;
    fs->block = 1024;
    if (le16(b + 24) == 0x4D5A) {
        fs->version = 3;
        fs->name = 4;
        fs->entry = 64;
        fs->inodes = le32(b);
        imap = le16(b + 6);
        zmap = le16(b + 8);
        fs->first_zone = le16(b + 10);
        log = le16(b + 12);
        fs->zones = le32(b + 20);
        fs->block = le16(b + 28);
        if (fs->block < 1024 || fs->block > 32768 || (fs->block & (fs->block - 1))) return -EINVAL;
    } else {
        uint32_t magic = le16(b + 16);
        fs->version = magic == 0x137F || magic == 0x138F ? 1 : magic == 0x2468 || magic == 0x2478 ? 2 : 0;
        if (!fs->version) return -EINVAL;
        fs->entry = magic == 0x137F || magic == 0x2468 ? 16 : 32;
        fs->inodes = le16(b);
        fs->zones = fs->version == 1 ? le16(b + 2) : le32(b + 20);
        imap = le16(b + 4);
        zmap = le16(b + 6);
        fs->first_zone = le16(b + 8);
        log = le16(b + 10);
    }
    fs->table = (2ULL + imap + zmap) * fs->block;
    uint64_t table_end = fs->table + (uint64_t)fs->inodes * (fs->version == 1 ? 32 : 64);
    /* Zones of several blocks were never used */
    if (log != 0 || imap == 0 || zmap == 0 || fs->inodes == 0 || fs->inodes > (uint64_t)imap * fs->block * 8
        || (uint64_t)fs->zones * fs->block > dev->sectors * 512 || fs->first_zone >= fs->zones
        || table_end > (uint64_t)fs->first_zone * fs->block) return -EINVAL;
    return 0;
}

static int minix_probe(block_device_t* dev) {
    minix_t fs;
    return read_super(dev, &fs) == 0;
}

static int minix_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    (void)options; (void)read_only;
    minix_t* fs = kmalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    int rc = read_super(dev, fs);
    if (rc == 0) rc = load_inode(fs, 1, root);
    if (rc == 0 && (*root)->type != VNODE_DIR) {
        vnode_unref(*root);
        rc = -EINVAL;
    }
    if (rc != 0) kfree(fs);
    else *state = fs;
    return rc;
}

static int minix_unmount(void* state, vnode_t* root) {
    minix_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    kfree(fs);
    return 0;
}

static filesystem_t minix_filesystem = {
    .name = "minix", .needs_device = 1, .can_write = 0,
    .probe = minix_probe, .mount = minix_mount, .unmount = minix_unmount,
};
FILESYSTEM(minix_filesystem);
