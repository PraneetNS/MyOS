/*
 * iso9660 - CD and DVD images, read-only.
 *
 * Names come from the best source on the disc: Rock Ridge (POSIX names, modes,
 * symbolic links, deep directories), then Joliet (UCS-2 names), then the plain
 * 8.3-like names, shown in lower case without the version. The mount options
 * norock and nojoliet skip a source, as on Linux.
 *
 * A file can have several extents: consecutive records with the same name, all
 * but the last with the multi-extent flag.
 */
#include "driver.h"
#include "filesystem.h"
#include "kheap.h"
#include "kmutex.h"
#include "errno.h"
#include <string.h>

#define SECTOR      2048U   /* directory records never cross such a boundary */
#define MAX_EXTENTS 64
#define MAX_CE      32      /* continuation areas of one record */
#define LINK_MAX_LEN 1023

enum { F_DIR = 2, F_ASSOCIATED = 4, F_MULTI = 0x80 };

typedef struct {
    uint32_t block;
    uint32_t size;
} extent_t;

/* One file as described by its directory record(s) */
typedef struct {
    char name[NAME_MAX + 1];
    char link[LINK_MAX_LEN + 1];
    uint32_t name_len, link_len;
    uint32_t mode, nlink, mtime, ino;
    uint32_t child;             /* CL: the directory was moved to this block */
    int is_dir, hidden, bad;
    int has_px, has_nm, link_open; /* link_open: the last component goes on */
    uint32_t extents;
    extent_t ext[MAX_EXTENTS];
} entry_t;

typedef struct {
    block_device_t* dev;
    uint64_t bytes;             /* device size */
    uint32_t block_size;
    int rock, joliet;
    uint32_t skip;              /* SUSP bytes to skip in each record */
    int live;
    kmutex_t lock;              /* guards the buffers below and directory cursors */
    uint64_t sector_at;         /* byte offset of the cached sector, or ~0 */
    uint8_t sector[SECTOR];
    uint8_t more[SECTOR];       /* continuation area */
    uint8_t rec[256];
    entry_t ent;
} isofs_t;

typedef struct {
    isofs_t* fs;
    int is_dir;
    uint32_t mode, nlink, mtime, ino, size;
    /* Directory: entry number `index` starts at `pos`; `last` is where the previous one started */
    uint32_t index, pos, last;
    char* link;
    uint32_t extents;
    extent_t ext[];
} isonode_t;

static const struct fs_ops iso_ops;

static uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t* p) { return le16(p) | le16(p + 2) << 16; }

static int read_at(isofs_t* fs, uint64_t off, void* buf, uint32_t len) {
    if (off > fs->bytes || len > fs->bytes - off) return -EIO;
    return block_read(fs->dev, off, buf, len);
}

static const char* find_char(const char* s, char c) {
    while (*s && *s != c) s++;
    return *s ? s : 0;
}

/* ---- directory records --------------------------------------------------- */

/* 7-byte date: years since 1900, month, day, h, m, s, offset from UTC in 15 minutes */
static uint32_t date_to_epoch(const uint8_t* d) {
    int y = 1900 + d[0], m = d[1], day = d[2];
    if (y < 1970 || y > 2105 || m < 1 || m > 12 || day < 1 || day > 31) return 0;
    if (m <= 2) { y--; m += 12; }
    int64_t days = 365LL * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + day - 1 - 719468;
    int64_t t = days * 86400 + d[3] * 3600 + d[4] * 60 + d[5] - (int8_t)d[6] * 900;
    return t < 0 || t > 0xFFFFFFFFLL ? 0 : (uint32_t)t;
}

/* Copy the record at *pos of a directory into fs->rec and advance. 1, 0 at the end, or -errno. */
static int next_record(isofs_t* fs, const extent_t* dir, uint32_t* pos, uint64_t* at) {
    while (*pos < dir->size) {
        uint32_t off = *pos % SECTOR;
        uint64_t base = (uint64_t)dir->block * fs->block_size + (*pos - off);
        if (fs->sector_at != base) {
            fs->sector_at = ~0ULL;
            int rc = read_at(fs, base, fs->sector, SECTOR);
            if (rc != 0) return rc;
            fs->sector_at = base;
        }
        uint32_t len = fs->sector[off];
        if (len == 0) { /* the rest of the sector is unused */
            if (*pos > 0xFFFFFFFFU - SECTOR) return 0;
            *pos += SECTOR - off;
            continue;
        }
        if (len < 34 || off + len > SECTOR || 33U + fs->sector[off + 32] > len) return -EIO;
        memcpy(fs->rec, fs->sector + off, len);
        *at = base + off;
        *pos += len;
        return 1;
    }
    return 0;
}

static void add_link_text(entry_t* e, const char* s, uint32_t n) {
    if (e->link_len + n > LINK_MAX_LEN) { e->bad = 1; return; }
    memcpy(e->link + e->link_len, s, n);
    e->link_len += n;
}

/* SL: a list of path components, each with flags and a length */
static void parse_link(entry_t* e, const uint8_t* p, uint32_t len) {
    while (len >= 2) {
        uint32_t flags = p[0], n = p[1];
        if (n > len - 2) { e->bad = 1; return; }
        if (e->link_len > 0 && !e->link_open && e->link[e->link_len - 1] != '/') add_link_text(e, "/", 1);
        if (flags & 2) add_link_text(e, ".", 1);
        else if (flags & 4) add_link_text(e, "..", 2);
        else if (flags & 8) add_link_text(e, "/", 1);
        else add_link_text(e, (const char*)p + 2, n);
        e->link_open = flags & 1;
        p += 2 + n;
        len -= 2 + n;
    }
}

/* The system use area of a record: SUSP entries, among them those of Rock Ridge */
static int parse_rock(isofs_t* fs, entry_t* e, const uint8_t* p, uint32_t len) {
    for (int areas = 0; ; areas++) {
        uint32_t ce_block = 0, ce_off = 0, ce_len = 0;
        while (len >= 4) {
            uint32_t n = p[2];
            if (n < 4 || n > len) break; /* padding, or damaged: ignore the rest */
#define IS(a, b) (p[0] == a && p[1] == b)
            if (IS('S', 'T')) break;
            if (IS('C', 'E') && n >= 28) {
                ce_block = le32(p + 4);
                ce_off = le32(p + 12);
                ce_len = le32(p + 20);
            } else if (IS('P', 'X') && n >= 36) {
                e->has_px = 1;
                e->mode = le32(p + 4);
                e->nlink = le32(p + 12);
            } else if (IS('N', 'M') && n >= 5 && !(p[4] & 6)) {
                if (!e->has_nm) e->name_len = 0;
                e->has_nm = 1;
                if (e->name_len + n - 5 > NAME_MAX) {
                    e->bad = 1;
                } else {
                    memcpy(e->name + e->name_len, p + 5, n - 5);
                    e->name_len += n - 5;
                }
            } else if (IS('S', 'L') && n >= 5) {
                parse_link(e, p + 5, n - 5);
            } else if (IS('C', 'L') && n >= 12) {
                e->child = le32(p + 4);
            } else if (IS('R', 'E')) {
                e->hidden = 1; /* moved here, shown where its CL entry is */
            }
#undef IS
            p += n;
            len -= n;
        }
        if (ce_len == 0) return 0;
        if (areas >= MAX_CE || ce_off >= SECTOR || ce_len > SECTOR - ce_off) return -EIO;
        int rc = read_at(fs, (uint64_t)ce_block * fs->block_size + ce_off, fs->more, ce_len);
        if (rc != 0) return rc;
        p = fs->more;
        len = ce_len;
    }
}

static void joliet_name(entry_t* e, const uint8_t* p, uint32_t len) {
    uint32_t n = 0;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        uint32_t c = (uint32_t)p[i] << 8 | p[i + 1];
        if (c == ';') break;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) { /* UTF-16, as newer discs have it */
            uint32_t lo = (uint32_t)p[i + 2] << 8 | p[i + 3];
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        if (c >= 0xD800 && c < 0xE000) c = '?';
        if (n + 4 > NAME_MAX) { e->bad = 1; break; }
        if (c < 0x80) {
            e->name[n++] = (char)c;
        } else if (c < 0x800) {
            e->name[n++] = (char)(0xC0 | c >> 6);
            e->name[n++] = (char)(0x80 | (c & 63));
        } else if (c < 0x10000) {
            e->name[n++] = (char)(0xE0 | c >> 12);
            e->name[n++] = (char)(0x80 | (c >> 6 & 63));
            e->name[n++] = (char)(0x80 | (c & 63));
        } else {
            e->name[n++] = (char)(0xF0 | c >> 18);
            e->name[n++] = (char)(0x80 | (c >> 12 & 63));
            e->name[n++] = (char)(0x80 | (c >> 6 & 63));
            e->name[n++] = (char)(0x80 | (c & 63));
        }
    }
    e->name_len = n;
}

static void plain_name(entry_t* e, const uint8_t* p, uint32_t len) {
    uint32_t n = 0;
    for (; n < len && p[n] != ';'; n++) e->name[n] = (char)(p[n] >= 'A' && p[n] <= 'Z' ? p[n] + 32 : p[n]);
    if (n > 1 && e->name[n - 1] == '.') n--; /* "README." is a name without extension */
    e->name_len = n;
}

/*
 * Read the next file of a directory into fs->ent. Skips "." and "..", hidden and
 * unusable records. 1, 0 at the end, or -errno.
 */
static int next_entry(isofs_t* fs, const extent_t* dir, uint32_t* pos) {
    entry_t* e = &fs->ent;
    const uint8_t* r = fs->rec;
    uint64_t at;
    int rc;
    while ((rc = next_record(fs, dir, pos, &at)) == 1) {
        uint32_t nl = r[32];
        if ((nl == 1 && r[33] <= 1) || (r[25] & F_ASSOCIATED)) continue;
        memset(e, 0, offsetof(entry_t, ext));
        e->is_dir = (r[25] & F_DIR) != 0;
        e->nlink = 1;
        e->mtime = date_to_epoch(r + 18);
        e->ino = (uint32_t)(at >> 5); /* a record has at least 34 bytes, so this is unique */
        if (r[26] | r[27]) e->bad = 1; /* interleaved files: nobody writes them */
        if (fs->joliet) joliet_name(e, r + 33, nl);
        else plain_name(e, r + 33, nl);
        if (fs->rock) {
            uint32_t use = 33 + nl + !(nl & 1) + fs->skip;
            if (use < r[0]) {
                rc = parse_rock(fs, e, r + use, r[0] - use);
                if (rc != 0) return rc;
            }
        }
        for (;;) {
            if (e->extents == MAX_EXTENTS) { e->bad = 1; }
            else {
                e->ext[e->extents].block = le32(r + 2) + r[1]; /* after the extended attributes */
                e->ext[e->extents++].size = le32(r + 10);
            }
            if (!(r[25] & F_MULTI) || e->is_dir) break;
            rc = next_record(fs, dir, pos, &at);
            if (rc < 0) return rc;
            if (rc == 0) return -EIO; /* the last part is missing */
        }
        if (e->hidden || e->bad || e->name_len == 0) continue;
        e->name[e->name_len] = '\0';
        e->link[e->link_len] = '\0';
        if (strlen(e->name) != e->name_len || find_char(e->name, '/')) continue;
        if (e->name[0] == '.' && (e->name_len == 1 || (e->name_len == 2 && e->name[1] == '.'))) continue;
        if (e->child) e->is_dir = 1;
        return 1;
    }
    return rc;
}

/* ---- vnodes -------------------------------------------------------------- */

static int make_vnode(isofs_t* fs, const entry_t* e, vnode_t** out) {
    uint64_t size = 0;
    for (uint32_t i = 0; i < e->extents; i++) size += e->ext[i].size;
    if (size > 0xFFFFFFFFULL) return -EOVERFLOW; /* vnodes have 32-bit sizes */
    int is_link = !e->is_dir && e->link_len > 0 && (!e->has_px || S_ISLNK(e->mode));
    /* Devices and sockets have no meaning here */
    if (e->has_px && !e->is_dir && !is_link && !S_ISREG(e->mode)) return -ENXIO;

    isonode_t* n = kmalloc(sizeof(*n) + e->extents * sizeof(extent_t) + (is_link ? e->link_len + 1 : 0));
    if (!n) return -ENOMEM;
    memset(n, 0, sizeof(*n));
    n->fs = fs;
    n->is_dir = e->is_dir;
    n->mode = e->is_dir ? S_IFDIR | (e->has_px ? e->mode & 07777 : 0555)
            : is_link ? S_IFLNK | 0777 : S_IFREG | (e->has_px ? e->mode & 07777 : 0555);
    n->nlink = e->nlink;
    n->mtime = e->mtime;
    n->ino = e->ino;
    n->size = is_link ? e->link_len : (uint32_t)size;
    n->extents = e->extents;
    memcpy(n->ext, e->ext, e->extents * sizeof(extent_t));
    if (is_link) {
        n->link = (char*)&n->ext[n->extents];
        memcpy(n->link, e->link, e->link_len + 1);
    }
    vnode_t* vn = vnode_alloc(e->is_dir ? VNODE_DIR : VNODE_FILE, &iso_ops, n);
    if (!vn) {
        kfree(n);
        return -ENFILE;
    }
    vn->size = e->is_dir ? 0 : n->size;
    __sync_fetch_and_add(&fs->live, 1);
    *out = vn;
    return 0;
}

/* A moved directory: its own "." record has the size */
static int follow_child(isofs_t* fs, entry_t* e) {
    extent_t dir = { e->child, SECTOR };
    uint32_t pos = 0;
    uint64_t at;
    int rc = next_record(fs, &dir, &pos, &at);
    if (rc < 0) return rc;
    if (rc == 0 || fs->rec[32] != 1 || fs->rec[33] != 0 || !(fs->rec[25] & F_DIR)) return -EIO;
    e->ext[0].block = e->child;
    e->ext[0].size = le32(fs->rec + 10);
    e->extents = 1;
    return 0;
}

static int iso_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    isonode_t* d = dir->fs_data;
    isofs_t* fs = d->fs;
    if (!d->is_dir) return -ENOTDIR;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    /* getdents looks up what readdir just gave, so start there and wrap around */
    uint32_t start = d->last, pos = start;
    int rc = -ENOENT, wrapped = start == 0;
    for (;;) {
        int r = next_entry(fs, &d->ext[0], &pos);
        if (r < 0) { rc = r; break; }
        if (r == 1 && strcmp(fs->ent.name, name) == 0) {
            rc = fs->ent.child ? follow_child(fs, &fs->ent) : 0;
            if (rc == 0) rc = make_vnode(fs, &fs->ent, out);
            break;
        }
        if (wrapped && (r == 0 || (start != 0 && pos >= start))) break;
        if (r == 0) {
            wrapped = 1;
            pos = 0;
        }
    }
    kmutex_unlock(&fs->lock);
    return rc;
}

static int iso_readdir(vnode_t* dir, uint64_t index64, struct dirent* e) {
    FS_POS32(index, index64, 0);
    isonode_t* d = dir->fs_data;
    isofs_t* fs = d->fs;
    if (!d->is_dir) return -ENOTDIR;
    if (index < 2) {
        e->d_name[0] = '.';
        e->d_name[1] = index ? '.' : '\0';
        e->d_name[2] = '\0';
        e->d_ino = d->ino;
        e->d_type = 2;
        e->d_size = 0;
        return 1;
    }
    index -= 2;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    if (index < d->index) d->index = d->pos = d->last = 0;
    int rc;
    for (;;) {
        uint32_t at = d->pos, pos = at;
        rc = next_entry(fs, &d->ext[0], &pos);
        if (rc != 1) break;
        d->pos = pos;
        d->last = at;
        if (d->index++ != index) continue;
        memcpy(e->d_name, fs->ent.name, fs->ent.name_len + 1);
        e->d_ino = fs->ent.ino;
        e->d_type = fs->ent.is_dir ? 2 : 1;
        e->d_size = fs->ent.is_dir ? 0 : fs->ent.ext[0].size;
        break;
    }
    kmutex_unlock(&fs->lock);
    return rc;
}

static int iso_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    isonode_t* n = vn->fs_data;
    if (n->is_dir) return -EISDIR;
    if (offset >= n->size) return 0;
    if (count > n->size - offset) count = n->size - offset;
    if (n->link) {
        memcpy(buf, n->link + offset, count);
        return (int)count;
    }
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    uint32_t done = 0;
    for (uint32_t i = 0; i < n->extents && done < count; i++) {
        if (offset >= n->ext[i].size) {
            offset -= n->ext[i].size;
            continue;
        }
        uint32_t len = n->ext[i].size - offset;
        if (len > count - done) len = count - done;
        int rc = read_at(n->fs, (uint64_t)n->ext[i].block * n->fs->block_size + offset, buf + done, len);
        if (rc != 0) return rc;
        done += len;
        offset = 0;
    }
    return (int)done;
}

static int iso_stat(vnode_t* vn, struct stat* st) {
    isonode_t* n = vn->fs_data;
    memset(st, 0, sizeof(*st));
    st->st_ino = n->ino;
    st->st_mode = n->mode;
    st->st_nlink = n->nlink;
    st->st_size = n->size;
    st->st_blksize = SECTOR;
    st->st_blocks = (uint32_t)(((uint64_t)n->size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = n->mtime;
    return 0;
}

static int iso_cleanup(vnode_t* vn) {
    isonode_t* n = vn->fs_data;
    __sync_fetch_and_sub(&n->fs->live, 1);
    kfree(n);
    return 0;
}

static const struct fs_ops iso_ops = {
    .lookup = iso_lookup, .read = iso_read, .readdir = iso_readdir, .stat = iso_stat, .cleanup = iso_cleanup,
};

/* ---- mount --------------------------------------------------------------- */

static int iso_probe(block_device_t* dev) {
    char id[6];
    return block_read(dev, 16 * SECTOR, id, 6) == 0 && memcmp(id + 1, "CD001", 5) == 0;
}

static int has_option(const char* options, const char* want) {
    uint32_t n = strlen(want);
    for (const char* o = options; o && *o;) {
        const char* end = find_char(o, ',');
        uint32_t len = end ? (uint32_t)(end - o) : strlen(o);
        if (len == n && memcmp(o, want, n) == 0) return 1;
        o = end ? end + 1 : 0;
    }
    return 0;
}

/* Rock Ridge is there if the root's "." record has an SP entry and a PX entry */
static int find_rock(isofs_t* fs, const extent_t* root) {
    uint32_t pos = 0;
    uint64_t at;
    int rc = next_record(fs, root, &pos, &at);
    if (rc != 1) return rc < 0 ? rc : -EIO;
    const uint8_t* p = fs->rec + 34;
    if (fs->rec[0] < 34 + 7 || memcmp(p, "SP\x07\x01\xBE\xEF", 6) != 0) return 0;
    fs->skip = p[6];
    memset(&fs->ent, 0, sizeof(fs->ent));
    if (parse_rock(fs, &fs->ent, p, fs->rec[0] - 34) == 0) fs->rock = fs->ent.has_px;
    return 0;
}

static int iso_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    (void)read_only;
    if (!iso_probe(dev)) return -EINVAL;
    isofs_t* fs = kmalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(*fs));
    kmutex_init(&fs->lock, "iso9660");
    fs->dev = dev;
    fs->bytes = dev->sectors * BLOCK_SECTOR;
    fs->sector_at = ~0ULL;

    extent_t plain = { 0, 0 }, joliet = { 0, 0 };
    uint32_t plain_bs = 0, joliet_bs = 0;
    uint8_t* v = fs->sector;
    int rc = -EINVAL;
    for (uint32_t i = 16; i < 16 + 64; i++) { /* volume descriptors, ended by type 255 */
        if (read_at(fs, (uint64_t)i * SECTOR, v, SECTOR) != 0 || memcmp(v + 1, "CD001", 5) != 0 || v[0] == 255) break;
        uint32_t bs = le16(v + 128);
        if (bs != 512 && bs != 1024 && bs != 2048) continue;
        extent_t e = { le32(v + 156 + 2) + v[156 + 1], le32(v + 156 + 10) };
        if (v[0] == 1 && !plain.size) {
            plain = e;
            plain_bs = bs;
        } else if (v[0] == 2 && !joliet.size && v[88] == '%' && v[89] == '/' && (v[90] == '@' || v[90] == 'C' || v[90] == 'E')) {
            joliet = e;
            joliet_bs = bs;
        }
    }
    if (!plain.size) goto fail;
    fs->block_size = plain_bs;
    if (!has_option(options, "norock")) {
        rc = find_rock(fs, &plain);
        if (rc != 0) goto fail;
    }
    if (!fs->rock && joliet.size && !has_option(options, "nojoliet")) {
        fs->joliet = 1;
        fs->block_size = joliet_bs;
        plain = joliet;
    }

    entry_t* e = &fs->ent;
    memset(e, 0, sizeof(*e));
    e->is_dir = 1;
    e->nlink = 1;
    e->ino = 2;
    e->extents = 1;
    e->ext[0] = plain;
    /* The first record must be the directory itself, or this is not a usable disc */
    e->child = plain.block;
    rc = follow_child(fs, e);
    if (rc != 0) goto fail;
    e->mtime = date_to_epoch(fs->rec + 18);
    rc = make_vnode(fs, e, root);
    if (rc != 0) goto fail;
    *state = fs;
    return 0;
fail:
    kmutex_destroy(&fs->lock);
    kfree(fs);
    return rc;
}

static int iso_unmount(void* state, vnode_t* root) {
    isofs_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    kmutex_destroy(&fs->lock);
    kfree(fs);
    return 0;
}

static filesystem_t iso_filesystem = {
    .name = "iso9660", .needs_device = 1, .can_write = 0,
    .probe = iso_probe, .mount = iso_mount, .unmount = iso_unmount,
};
FILESYSTEM(iso_filesystem);
