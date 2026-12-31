/*
 * squashfs - compressed read-only file system, version 4.0 with zlib compression.
 *
 * All numbers are little-endian. Inodes, directories and small tables are in "metadata":
 * a chain of blocks of up to 8 KB, each with a 2-byte header. A place in it is the
 * position of a block on the disk plus an offset in the unpacked block. File contents are
 * in blocks of block_size; the tail of a file can share a "fragment" block with others.
 *
 * Unpacked blocks are kept in two small caches. A block is pinned while it is copied out,
 * and the lock is not held then: the destination can be user memory, where a page fault
 * may read another file.
 */
#include "driver.h"
#include "filesystem.h"
#include "inflate.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "errno.h"
#include <string.h>

#define META_SIZE   8192U
#define META_SLOTS  8
#define DATA_SLOTS  16
#define INPUT_SIZE  2048U
#define NONE        0xFFFFFFFFU
#define UNCOMPRESSED_DATA 0x1000000U
#define LINK_MAX_LEN 1023

enum { T_DIR = 1, T_FILE, T_LINK, T_BLOCK, T_CHAR, T_FIFO, T_SOCKET, T_EXTENDED = 7 };

typedef struct {
    uint64_t at;            /* position on the disk, ~0: empty */
    uint64_t next;          /* metadata: the block after this one */
    uint32_t len;           /* unpacked */
    uint32_t used;
    int pins;
    int temporary;          /* not part of the cache; freed when unpinned */
    uint8_t* data;
} slot_t;

typedef struct {
    uint64_t block;
    uint32_t off;
} place_t;

typedef struct {
    block_device_t* dev;
    uint64_t bytes;         /* used by the file system */
    uint32_t block_size;
    uint32_t fragments;
    uint64_t inodes, dirs, fragment_table;
    int live;
    int data_slots;
    kmutex_t lock;          /* caches, inflate state and cursors */
    uint32_t clock;
    slot_t meta[META_SLOTS];
    slot_t data[DATA_SLOTS];
    uint64_t in_at, in_end; /* input of the running decompression */
    uint8_t input[INPUT_SIZE];
    inflate_t z;
} squash_t;

/* Position in a directory */
typedef struct {
    uint32_t index;         /* number of the next entry */
    uint32_t left;          /* bytes of the listing still to read */
    uint32_t count;         /* entries left under the current header */
    uint32_t inode_block, inode_base;
    place_t at;
} dircur_t;

typedef struct {
    squash_t* fs;
    int type;
    uint32_t mode, mtime, nlink, ino, size;
    /* Files: the list of block sizes, and a cursor in it */
    uint64_t start;
    uint32_t fragment, frag_off;
    place_t list;
    uint32_t cur_block;
    uint64_t cur_start;
    place_t cur;
    /* Directories */
    dircur_t first, now, last;
    char link[];
} sqnode_t;

typedef struct {
    char name[NAME_MAX + 2];
    int type;
    uint32_t ino;
    uint32_t block, off;    /* of the inode */
} sqentry_t;

static const struct fs_ops squash_ops;

static uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t* p) { return le16(p) | le16(p + 2) << 16; }
static uint64_t le64(const uint8_t* p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static int read_at(squash_t* fs, uint64_t off, void* buf, uint32_t len) {
    if (off > fs->bytes || len > fs->bytes - off) return -EIO;
    return block_read(fs->dev, off, buf, len);
}

/* ---- caches -------------------------------------------------------------- */

static int refill(inflate_t* z) {
    squash_t* fs = z->user;
    uint64_t n = fs->in_end - fs->in_at;
    if (n == 0) return -EIO;
    if (n > INPUT_SIZE) n = INPUT_SIZE;
    int rc = read_at(fs, fs->in_at, fs->input, (uint32_t)n);
    if (rc != 0) return rc;
    fs->in_at += n;
    z->next = fs->input;
    z->avail = (uint32_t)n;
    return 0;
}

/* Unpack len bytes of the disk into out. Returns the size or -errno. */
static int unpack(squash_t* fs, uint64_t at, uint32_t len, int packed, uint8_t* out, uint32_t cap) {
    if (at > fs->bytes || len > fs->bytes - at || len == 0) return -EIO;
    if (!packed) {
        if (len > cap) return -EIO;
        int rc = read_at(fs, at, out, len);
        return rc != 0 ? rc : (int)len;
    }
    fs->in_at = at;
    fs->in_end = at + len;
    fs->z.avail = 0;
    fs->z.refill = refill;
    fs->z.user = fs;
    return zlib_inflate(&fs->z, out, cap);
}

/* Find the block at `at`, or a slot to put it in (then *hit is 0). The result is pinned. */
static slot_t* get_slot(squash_t* fs, slot_t* slots, int n, uint32_t size, uint64_t at, int* hit) {
    slot_t* pick = 0;
    *hit = 0;
    for (int i = 0; i < n; i++) {
        slot_t* s = &slots[i];
        if (s->data && s->at == at) {
            *hit = 1;
            pick = s;
            break;
        }
        if (s->pins == 0 && s->data && (!pick || s->used < pick->used)) pick = s;
    }
    if (!*hit) {
        /* Grow the cache up to n slots. When memory is short, the oldest slot has to do. */
        for (int i = 0; i < n; i++) {
            if (slots[i].data) continue;
            slots[i].data = kmalloc(size);
            if (slots[i].data) pick = &slots[i];
            break;
        }
        if (!pick) { /* all are being copied from */
            pick = kmalloc(sizeof(*pick));
            if (!pick) return 0;
            memset(pick, 0, sizeof(*pick));
            pick->data = kmalloc(size);
            if (!pick->data) {
                kfree(pick);
                return 0;
            }
            pick->temporary = 1;
        }
        pick->at = ~0ULL; /* not valid until the block is unpacked */
    }
    pick->pins++;
    pick->used = ++fs->clock;
    return pick;
}

static void put_slot(slot_t* s) {
    s->pins--;
    if (s->temporary) {
        kfree(s->data);
        kfree(s);
    }
}

static int get_meta(squash_t* fs, uint64_t at, slot_t** out) {
    int hit;
    slot_t* s = get_slot(fs, fs->meta, META_SLOTS, META_SIZE, at, &hit);
    if (!s) return -ENOMEM;
    if (!hit) {
        uint8_t h[2];
        int rc = read_at(fs, at, h, 2);
        uint32_t len = le16(h) & 0x7FFF;
        if (rc == 0) rc = len > META_SIZE ? -EIO : unpack(fs, at + 2, len, !(le16(h) & 0x8000), s->data, META_SIZE);
        if (rc <= 0) { /* an empty block would let readers loop */
            put_slot(s);
            return rc ? rc : -EIO;
        }
        s->len = (uint32_t)rc;
        s->next = at + 2 + len;
        s->at = at;
    }
    *out = s;
    return 0;
}

/* Copy len bytes of metadata (or skip them) and advance. buf is kernel memory. */
static int read_meta(squash_t* fs, place_t* p, void* buf, uint32_t len) {
    uint8_t* to = buf;
    while (len > 0) {
        slot_t* s;
        int rc = get_meta(fs, p->block, &s);
        if (rc != 0) return rc;
        if (p->off > s->len) {
            put_slot(s);
            return -EIO;
        }
        uint32_t n = s->len - p->off;
        if (n > len) n = len;
        if (to) {
            memcpy(to, s->data + p->off, n);
            to += n;
        }
        p->off += n;
        len -= n;
        if (p->off == s->len) {
            p->block = s->next;
            p->off = 0;
        }
        put_slot(s);
    }
    return 0;
}

/* A block of file contents. size is the word from the block list. */
static int get_data(squash_t* fs, uint64_t at, uint32_t size, slot_t** out) {
    uint32_t len = size & ~UNCOMPRESSED_DATA;
    if (len == 0 || len > fs->block_size) return -EIO;
    int hit;
    slot_t* s = get_slot(fs, fs->data, fs->data_slots, fs->block_size, at, &hit);
    if (!s) return -ENOMEM;
    if (!hit) {
        int rc = unpack(fs, at, len, !(size & UNCOMPRESSED_DATA), s->data, fs->block_size);
        if (rc < 0) {
            put_slot(s);
            return rc;
        }
        s->len = (uint32_t)rc;
        s->at = at;
    }
    *out = s;
    return 0;
}

/* ---- inodes -------------------------------------------------------------- */

static int load_inode(squash_t* fs, uint32_t block, uint32_t off, vnode_t** out) {
    place_t p = { fs->inodes + block, off };
    uint8_t h[16], b[40];
    if (off >= META_SIZE) return -EIO;
    int rc = read_meta(fs, &p, h, 16);
    if (rc != 0) return rc;
    uint32_t type = le16(h);
    int extended = type > T_EXTENDED;
    if (type == 0 || type > 2 * T_EXTENDED) return -EIO;
    if (extended) type -= T_EXTENDED;
    if (type > T_LINK) return -ENXIO; /* devices, pipes and sockets have no meaning here */

    sqnode_t t;
    memset(&t, 0, sizeof(t));
    t.fs = fs;
    t.type = (int)type;
    t.mode = le16(h + 2) & 07777;
    t.mtime = le32(h + 8);
    t.ino = le32(h + 12);
    uint32_t link_len = 0;
    if (type == T_DIR) {
        rc = read_meta(fs, &p, b, extended ? 24 : 16);
        if (rc != 0) return rc;
        t.nlink = le32(extended ? b : b + 4);
        uint32_t size = extended ? le32(b + 4) : le16(b + 8);
        t.first.at.block = fs->dirs + le32(extended ? b + 8 : b);
        t.first.at.off = le16(extended ? b + 18 : b + 10);
        t.first.left = size > 3 ? size - 3 : 0; /* 3 is for "." and "..", which are not stored */
        t.now = t.last = t.first;
    } else if (type == T_FILE) {
        rc = read_meta(fs, &p, b, extended ? 40 : 16);
        if (rc != 0) return rc;
        uint64_t size = extended ? le64(b + 8) : le32(b + 12);
        if (size > 0xFFFFFFFFULL) return -EOVERFLOW; /* vnodes have 32-bit sizes */
        t.size = (uint32_t)size;
        t.start = extended ? le64(b) : le32(b);
        t.nlink = extended ? le32(b + 24) : 1;
        t.fragment = le32(extended ? b + 28 : b + 4);
        t.frag_off = le32(extended ? b + 32 : b + 8);
        if (t.start > fs->bytes) return -EIO;
        t.list = t.cur = p;
        t.cur_start = t.start;
    } else {
        rc = read_meta(fs, &p, b, 8);
        if (rc != 0) return rc;
        t.nlink = le32(b);
        t.size = link_len = le32(b + 4);
        if (link_len == 0 || link_len > LINK_MAX_LEN) return -EIO;
    }

    sqnode_t* n = kmalloc(sizeof(*n) + link_len + 1);
    if (!n) return -ENOMEM;
    memcpy(n, &t, sizeof(t));
    if (link_len) rc = read_meta(fs, &p, n->link, link_len);
    n->link[link_len] = '\0';
    vnode_t* vn = rc == 0 ? vnode_alloc(type == T_DIR ? VNODE_DIR : VNODE_FILE, &squash_ops, n) : 0;
    if (!vn) {
        kfree(n);
        return rc ? rc : -ENFILE;
    }
    vn->size = n->size;
    __sync_fetch_and_add(&fs->live, 1);
    *out = vn;
    return 0;
}

/* ---- directories --------------------------------------------------------- */

/* Read the entry at c and advance. 1, 0 at the end, or -errno. */
static int next_entry(squash_t* fs, dircur_t* c, sqentry_t* e) {
    uint8_t b[12];
    for (;;) {
        int rc;
        if (c->count == 0) {
            if (c->left == 0) return 0;
            if (c->left < 12) return -EIO;
            rc = read_meta(fs, &c->at, b, 12);
            if (rc != 0) return rc;
            c->left -= 12;
            c->count = le32(b) + 1;
            c->inode_block = le32(b + 4);
            c->inode_base = le32(b + 8);
            if (c->count == 0 || c->count > 256) return -EIO;
        }
        if (c->left < 8) return -EIO;
        rc = read_meta(fs, &c->at, b, 8);
        if (rc != 0) return rc;
        uint32_t len = le16(b + 6) + 1;
        if (len > 256 || c->left - 8 < len) return -EIO;
        rc = read_meta(fs, &c->at, e->name, len);
        if (rc != 0) return rc;
        c->left -= 8 + len;
        c->count--;
        e->name[len] = '\0';
        e->off = le16(b);
        e->ino = c->inode_base + (uint32_t)(int16_t)le16(b + 2);
        e->type = (int)le16(b + 4);
        e->block = c->inode_block;
        int usable = len <= NAME_MAX && strcmp(e->name, ".") != 0 && strcmp(e->name, "..") != 0;
        for (uint32_t i = 0; i < len; i++)
            if (e->name[i] == '/' || e->name[i] == '\0') usable = 0;
        if (!usable) continue;
        c->index++;
        return 1;
    }
}

static int squash_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    sqnode_t* d = dir->fs_data;
    squash_t* fs = d->fs;
    if (d->type != T_DIR) return -ENOTDIR;
    sqentry_t* e = kmalloc(sizeof(*e));
    if (!e) return -ENOMEM;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    /* getdents looks up what readdir just gave, so start there and wrap around */
    dircur_t c = d->last;
    uint32_t stop = c.index;
    int rc, wrapped = stop == 0;
    for (;;) {
        rc = wrapped && stop != 0 && c.index >= stop ? 0 : next_entry(fs, &c, e);
        if (rc == 1 && strcmp(e->name, name) == 0) {
            rc = load_inode(fs, e->block, e->off, out);
            break;
        }
        if (rc == 1) continue;
        if (rc == 0 && !wrapped) {
            wrapped = 1;
            c = d->first;
            continue;
        }
        if (rc == 0) rc = -ENOENT;
        break;
    }
    kmutex_unlock(&fs->lock);
    kfree(e);
    return rc;
}

static int squash_readdir(vnode_t* dir, uint64_t index64, struct dirent* out) {
    FS_POS32(index, index64, 0);
    sqnode_t* d = dir->fs_data;
    squash_t* fs = d->fs;
    if (d->type != T_DIR) return -ENOTDIR;
    if (index < 2) {
        out->d_name[0] = '.';
        out->d_name[1] = index ? '.' : '\0';
        out->d_name[2] = '\0';
        out->d_ino = d->ino;
        out->d_type = 2;
        out->d_size = 0;
        return 1;
    }
    index -= 2;
    sqentry_t* e = kmalloc(sizeof(*e));
    if (!e) return -ENOMEM;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    if (index < d->now.index) d->now = d->last = d->first;
    int rc;
    do {
        dircur_t at = d->now, next = at;
        rc = next_entry(fs, &next, e);
        if (rc != 1) break;
        d->last = at;
        d->now = next;
    } while (d->now.index <= index);
    kmutex_unlock(&fs->lock);
    if (rc == 1) {
        memcpy(out->d_name, e->name, strlen(e->name) + 1);
        out->d_ino = e->ino;
        out->d_type = e->type == T_DIR ? 2 : 1;
        out->d_size = 0;
    }
    kfree(e);
    return rc;
}

/* ---- files --------------------------------------------------------------- */

/* Move the cursor of a file to a block, and read the size word of that block */
static int seek_block(sqnode_t* n, uint32_t block, uint32_t* size) {
    squash_t* fs = n->fs;
    if (block < n->cur_block) {
        n->cur_block = 0;
        n->cur_start = n->start;
        n->cur = n->list;
    }
    uint8_t words[128];
    while (n->cur_block < block) {
        uint32_t k = block - n->cur_block;
        if (k > sizeof(words) / 4) k = sizeof(words) / 4;
        place_t p = n->cur;
        int rc = read_meta(fs, &p, words, k * 4);
        if (rc != 0) return rc;
        uint64_t start = n->cur_start;
        for (uint32_t i = 0; i < k; i++) start += le32(words + i * 4) & ~UNCOMPRESSED_DATA;
        if (start > fs->bytes) return -EIO;
        n->cur = p;
        n->cur_start = start;
        n->cur_block += k;
    }
    place_t p = n->cur;
    int rc = read_meta(fs, &p, words, 4);
    *size = le32(words);
    return rc;
}

/* The fragment block with the tail of a file */
static int get_fragment(squash_t* fs, uint32_t number, slot_t** out) {
    uint8_t b[16];
    if (number >= fs->fragments) return -EIO;
    int rc = read_at(fs, fs->fragment_table + (uint64_t)(number / 512) * 8, b, 8);
    if (rc != 0) return rc;
    place_t p = { le64(b), number % 512 * 16 };
    rc = read_meta(fs, &p, b, 16);
    return rc != 0 ? rc : get_data(fs, le64(b), le32(b + 8), out);
}

static int squash_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    sqnode_t* n = vn->fs_data;
    squash_t* fs = n->fs;
    if (n->type == T_DIR) return -EISDIR;
    if (offset >= n->size) return 0;
    if (count > n->size - offset) count = n->size - offset;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    if (n->type == T_LINK) {
        memcpy(buf, n->link + offset, count);
        return (int)count;
    }
    uint32_t done = 0;
    int rc = 0;
    while (done < count) {
        uint32_t pos = offset + done, block = pos / fs->block_size, at = pos % fs->block_size;
        uint32_t want = n->size - (pos - at); /* bytes of the file in this block */
        if (want > fs->block_size) want = fs->block_size;
        uint32_t len = want - at, base = 0, size = 0;
        if (len > count - done) len = count - done;

        slot_t* s = 0;
        kmutex_lock(&fs->lock);
        kmutex_begin_long_op(&fs->lock);
        if (want < fs->block_size && n->fragment != NONE) {
            rc = get_fragment(fs, n->fragment, &s);
            base = n->frag_off;
            if (rc == 0 && (base > s->len || want > s->len - base)) rc = -EIO;
        } else {
            rc = seek_block(n, block, &size);
            if (rc == 0 && size != 0) { /* 0 is a hole */
                rc = get_data(fs, n->cur_start, size, &s);
                if (rc == 0 && s->len != want) rc = -EIO;
            }
        }
        if (rc != 0 && s) {
            put_slot(s);
            s = 0;
        }
        kmutex_unlock(&fs->lock);
        if (rc != 0) break;
        if (!s) {
            memset(buf + done, 0, len);
        } else {
            memcpy(buf + done, s->data + base + at, len);
            kmutex_lock(&fs->lock);
            put_slot(s);
            kmutex_unlock(&fs->lock);
        }
        done += len;
    }
    return done > 0 ? (int)done : rc;
}

static int squash_stat(vnode_t* vn, struct stat* st) {
    sqnode_t* n = vn->fs_data;
    memset(st, 0, sizeof(*st));
    st->st_ino = n->ino;
    st->st_mode = n->mode | (n->type == T_DIR ? S_IFDIR : n->type == T_LINK ? S_IFLNK : S_IFREG);
    st->st_nlink = n->nlink;
    st->st_size = n->size;
    st->st_blksize = n->fs->block_size;
    st->st_blocks = (uint32_t)(((uint64_t)n->size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = n->mtime;
    return 0;
}

static int squash_cleanup(vnode_t* vn) {
    sqnode_t* n = vn->fs_data;
    __sync_fetch_and_sub(&n->fs->live, 1);
    kfree(n);
    return 0;
}

static const struct fs_ops squash_ops = {
    .lookup = squash_lookup, .read = squash_read, .readdir = squash_readdir, .stat = squash_stat, .cleanup = squash_cleanup,
};

/* ---- mount --------------------------------------------------------------- */

static int squash_probe(block_device_t* dev) {
    char magic[4];
    return block_read(dev, 0, magic, 4) == 0 && memcmp(magic, "hsqs", 4) == 0;
}

static void free_fs(squash_t* fs) {
    for (int i = 0; i < META_SLOTS; i++) kfree(fs->meta[i].data);
    for (int i = 0; i < DATA_SLOTS; i++) kfree(fs->data[i].data);
    kmutex_destroy(&fs->lock);
    kfree(fs);
}

static int squash_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    static const char* const compressor[] = { "?", "gzip", "lzma", "lzo", "xz", "lz4", "zstd" };
    (void)options; (void)read_only;
    if (!squash_probe(dev)) return -EINVAL;
    uint8_t b[96];
    int rc = block_read(dev, 0, b, sizeof(b));
    if (rc != 0) return rc;
    uint32_t size = le32(b + 12), kind = le16(b + 20);
    uint64_t bytes = le64(b + 40);
    if (le16(b + 28) != 4 || le16(b + 30) != 0) {
        kprintf("[squashfs] version %u.%u is not supported\n", le16(b + 28), le16(b + 30));
        return -EOPNOTSUPP;
    }
    if (kind != 1) {
        kprintf("[squashfs] %s compression is not supported, only gzip\n", compressor[kind <= 6 ? kind : 0]);
        return -EOPNOTSUPP;
    }
    if (size < 4096 || size > 1048576 || (size & (size - 1)) || bytes < sizeof(b) || bytes > dev->sectors * BLOCK_SECTOR) return -EINVAL;

    squash_t* fs = kmalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(*fs));
    kmutex_init(&fs->lock, "squashfs");
    fs->dev = dev;
    fs->bytes = bytes;
    fs->block_size = size;
    fs->fragments = le32(b + 16);
    fs->inodes = le64(b + 64);
    fs->dirs = le64(b + 72);
    fs->fragment_table = le64(b + 80);
    /* 256 KB of file data, but at least two blocks: contents and tails alternate */
    fs->data_slots = (int)(262144 / size);
    if (fs->data_slots > DATA_SLOTS) fs->data_slots = DATA_SLOTS;
    if (fs->data_slots < 2) fs->data_slots = 2;
    rc = -EINVAL;
    if (fs->inodes >= bytes || fs->dirs >= bytes || (fs->fragments && fs->fragment_table >= bytes)) goto fail;
    uint64_t ref = le64(b + 32);
    if (ref >> 48) goto fail;
    rc = load_inode(fs, (uint32_t)(ref >> 16), (uint32_t)(ref & 0xFFFF), root);
    if (rc != 0) goto fail;
    if ((*root)->type != VNODE_DIR) {
        vnode_unref(*root);
        rc = -EINVAL;
        goto fail;
    }
    *state = fs;
    return 0;
fail:
    free_fs(fs);
    return rc;
}

static int squash_unmount(void* state, vnode_t* root) {
    squash_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    free_fs(fs);
    return 0;
}

static filesystem_t squash_filesystem = {
    .name = "squashfs", .needs_device = 1, .can_write = 0,
    .probe = squash_probe, .mount = squash_mount, .unmount = squash_unmount,
};
FILESYSTEM(squash_filesystem);
