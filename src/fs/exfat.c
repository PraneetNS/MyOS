/*
 * exFAT - the file system of large memory cards and USB sticks. Reads and writes.
 *
 * A directory is a list of 32-byte entries. A file is a set of 3 to 19 of them: the file
 * entry (attributes, times, checksum over the set), the stream entry (sizes, first cluster)
 * and 1 to 17 name entries with 15 UTF-16 units each. A bitmap says which clusters are in
 * use. A file whose clusters are in a row has the NoFatChain flag, and then the FAT says
 * nothing about it; otherwise they are chained through the FAT, as in older FATs.
 *
 * Every file in use has one node, shared by all who have it open. A node holds a reference
 * to the node of its directory. fs->lock guards everything.
 *
 * New structures are written before the entry that refers to them, and entries are cleared
 * before their clusters are freed, so a crash can lose clusters but not mix up files.
 *
 * Limits: files below 4 GB (vnodes have 32-bit sizes); names of more than 255 bytes in UTF-8
 * are not shown; volumes with two FATs, a scattered bitmap or a damaged up-case table are
 * mounted read-only.
 */
#include "driver.h"
#include "filesystem.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "rtc.h"
#include "io.h"
#include "errno.h"
#include <string.h>

#define ENTRY       32U
#define MAX_SET     19
#define END_OF_CHAIN 0xFFFFFFFFU
#define MAX_DIR     (256U << 20)    /* by the specification */

enum { E_END = 0, E_BITMAP = 0x81, E_UPCASE = 0x82, E_FILE = 0x85, E_STREAM = 0xC0, E_NAME = 0xC1 };
enum { ATTR_RO = 1, ATTR_DIR = 0x10, ATTR_ARCHIVE = 0x20 };
enum { VOLUME_DIRTY = 2 };

typedef struct exfat exfat_t;

typedef struct exnode {
    exfat_t* fs;
    struct exnode *next, *prev;     /* all nodes that have a directory entry */
    struct exnode* dir;             /* holds a reference; 0 for the root */
    uint32_t index;                 /* of the file entry in the directory */
    int refs;                       /* one for each vnode and child node */
    vnode_t* vn;                    /* the live vnode, not referenced */
    int is_dir, gone;
    uint32_t attr, mtime, ctime;
    uint32_t first;                 /* 0: nothing allocated */
    int in_a_row;                   /* NoFatChain */
    uint32_t clusters;
    uint64_t size, valid;           /* bytes from valid to size read as zeros */
    uint32_t cur_index, cur;        /* cluster number cur_index of the file is cur; cur 0: unknown */
} exnode_t;

struct exfat {
    block_device_t* dev;
    int read_only;
    uint32_t shift;                 /* cluster size is 1 << shift */
    uint32_t cluster_count;         /* valid clusters are 2 .. cluster_count + 1 */
    uint64_t fat, heap;             /* byte positions */
    uint64_t bitmap;                /* byte position; it is in one piece */
    uint32_t hint;                  /* where to look for free clusters */
    uint16_t flags;                 /* of the volume, as found */
    int marked;                     /* the dirty flag is set on the disk by us */
    int live;                       /* vnodes */
    exnode_t* nodes;
    exnode_t* root;
    kmutex_t lock;
    uint16_t* upcase[256];          /* 256 characters each, 0: unchanged */
    /* Buffers, used under the lock */
    uint64_t sector_at;             /* cached directory sector, or ~0 */
    uint8_t sector[512];
    uint8_t set[MAX_SET * ENTRY];   /* the entry set found last */
    uint16_t name[256];             /* its name */
    uint32_t name_len;
    uint16_t want[256];             /* the name searched for */
    uint8_t work[512];
};

static const struct fs_ops exfat_ops;

static uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t* p) { return le16(p) | le16(p + 2) << 16; }
static uint64_t le64(const uint8_t* p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t* p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t cluster_size(const exfat_t* fs) { return 1U << fs->shift; }
static int is_cluster(const exfat_t* fs, uint32_t c) { return c >= 2 && c - 2 < fs->cluster_count; }
static uint64_t cluster_at(const exfat_t* fs, uint32_t c) { return fs->heap + ((uint64_t)(c - 2) << fs->shift); }

/* ---- device -------------------------------------------------------------- */

static int dev_write(exfat_t* fs, uint64_t at, const void* buf, uint32_t len) {
    if (fs->read_only) return -EROFS;
    if (!fs->marked) { /* before the first change: tell others that we did not finish */
        uint8_t b[2];
        put16(b, fs->flags | VOLUME_DIRTY);
        int rc = block_write(fs->dev, 106, b, 2);
        b[0] = 0xFF; /* percentage in use: unknown */
        if (rc == 0) rc = block_write(fs->dev, 112, b, 1);
        if (rc != 0) return rc;
        fs->marked = 1;
    }
    if (fs->sector_at != ~0ULL && at < fs->sector_at + 512 && at + len > fs->sector_at) fs->sector_at = ~0ULL;
    return block_write(fs->dev, at, buf, len);
}

static int write_zeros(exfat_t* fs, uint64_t at, uint64_t len) {
    uint32_t cap = len < 32768 ? (uint32_t)len : 32768;
    if (len == 0) return 0;
    uint8_t* z = kmalloc(cap);
    if (!z) return -ENOMEM;
    memset(z, 0, cap);
    int rc = 0;
    while (len > 0 && rc == 0) {
        uint32_t n = len < cap ? (uint32_t)len : cap;
        rc = dev_write(fs, at, z, n);
        at += n;
        len -= n;
    }
    kfree(z);
    return rc;
}

/* ---- FAT and bitmap ------------------------------------------------------ */

/* The cluster after c, 0 at the end of the chain, or a negative errno in *rc */
static uint32_t fat_next(exfat_t* fs, uint32_t c, int* rc) {
    uint8_t b[4];
    *rc = is_cluster(fs, c) ? block_read(fs->dev, fs->fat + (uint64_t)c * 4, b, 4) : -EIO;
    if (*rc != 0) return 0;
    uint32_t v = le32(b);
    if (v == END_OF_CHAIN) return 0;
    if (!is_cluster(fs, v)) *rc = -EIO;
    return *rc == 0 ? v : 0;
}

static int fat_set(exfat_t* fs, uint32_t c, uint32_t v) {
    uint8_t b[4];
    put32(b, v);
    return dev_write(fs, fs->fat + (uint64_t)c * 4, b, 4);
}

/* Chain n clusters in a row, starting at c; the last one points to `end` */
static int fat_chain(exfat_t* fs, uint32_t c, uint32_t n, uint32_t end) {
    while (n > 0) {
        uint32_t k = n < sizeof(fs->work) / 4 ? n : sizeof(fs->work) / 4;
        for (uint32_t i = 0; i < k; i++) put32(fs->work + i * 4, i + 1 == n ? end : c + i + 1);
        int rc = dev_write(fs, fs->fat + (uint64_t)c * 4, fs->work, k * 4);
        if (rc != 0) return rc;
        c += k;
        n -= k;
    }
    return 0;
}

/* Set or clear n bits of the bitmap, for clusters from c on */
static int bitmap_mark(exfat_t* fs, uint32_t c, uint32_t n, int used) {
    if (n == 0) return 0;
    if (!is_cluster(fs, c) || n > fs->cluster_count - (c - 2)) return -EIO;
    uint32_t bit = c - 2;
    while (n > 0) {
        uint32_t byte = bit / 8, len = (bit + n - 1) / 8 - byte + 1;
        if (len > sizeof(fs->work)) len = sizeof(fs->work);
        int rc = block_read(fs->dev, fs->bitmap + byte, fs->work, len);
        if (rc != 0) return rc;
        for (; n > 0 && bit / 8 < byte + len; bit++, n--) {
            uint8_t mask = (uint8_t)(1 << bit % 8);
            if (used) fs->work[bit / 8 - byte] |= mask;
            else fs->work[bit / 8 - byte] &= (uint8_t)~mask;
        }
        rc = dev_write(fs, fs->bitmap + byte, fs->work, len);
        if (rc != 0) return rc;
    }
    return 0;
}

/* Find and take up to `most` free clusters in a row, best at `want`. The number is in *n. */
static int alloc_run(exfat_t* fs, uint32_t want, uint32_t most, uint32_t* start, uint32_t* n) {
    uint32_t total = fs->cluster_count, bit = is_cluster(fs, want) ? want - 2 : is_cluster(fs, fs->hint) ? fs->hint - 2 : 0;
    uint32_t have = 0, loaded = ~0U;
    for (uint32_t steps = 0; steps < total; steps++, bit++) {
        if (bit == total) {
            if (have) break;
            bit = 0;
        }
        uint32_t chunk = bit / 8 / sizeof(fs->work);
        if (chunk != loaded) {
            uint32_t at = chunk * sizeof(fs->work), len = (total + 7) / 8 - at;
            int rc = block_read(fs->dev, fs->bitmap + at, fs->work, len < sizeof(fs->work) ? len : sizeof(fs->work));
            if (rc != 0) return rc;
            loaded = chunk;
        }
        if (fs->work[bit / 8 % sizeof(fs->work)] >> bit % 8 & 1) {
            if (have) break;
            continue;
        }
        if (have++ == 0) *start = bit + 2;
        if (have == most) break;
    }
    if (have == 0) return -ENOSPC;
    *n = have;
    fs->hint = *start + have;
    return bitmap_mark(fs, *start, have, 1);
}

/* ---- clusters of a node -------------------------------------------------- */

/* Cluster number i of the file */
static int find_cluster(exnode_t* n, uint32_t i, uint32_t* out) {
    if (i >= n->clusters) return -EIO;
    if (n->in_a_row) {
        *out = n->first + i;
        return 0;
    }
    if (!n->cur || i < n->cur_index) {
        n->cur = n->first;
        n->cur_index = 0;
    }
    while (n->cur_index < i) { /* clusters limits it, so a loop in the FAT ends */
        int rc;
        uint32_t c = fat_next(n->fs, n->cur, &rc);
        if (rc != 0 || c == 0) return rc ? rc : -EIO;
        n->cur = c;
        n->cur_index++;
    }
    *out = n->cur;
    return 0;
}

/* The disk position of a byte of the file, and how many bytes (at most len) follow in a row */
static int map(exnode_t* n, uint64_t pos, uint32_t len, uint64_t* at, uint32_t* run) {
    exfat_t* fs = n->fs;
    uint32_t i = (uint32_t)(pos >> fs->shift), off = (uint32_t)(pos & (cluster_size(fs) - 1)), c, next;
    int rc = find_cluster(n, i, &c);
    if (rc != 0) return rc;
    *at = cluster_at(fs, c) + off;
    uint32_t got = cluster_size(fs) - off;
    while (got < len && find_cluster(n, ++i, &next) == 0 && next == c + 1) {
        got += cluster_size(fs);
        c = next;
    }
    *run = got < len ? got : len;
    return 0;
}

static int read_bytes(exnode_t* n, uint64_t pos, uint8_t* buf, uint32_t len) {
    while (len > 0) {
        uint64_t at;
        uint32_t run;
        int rc = map(n, pos, len, &at, &run);
        if (rc == 0) rc = block_read(n->fs->dev, at, buf, run);
        if (rc != 0) return rc;
        pos += run;
        buf += run;
        len -= run;
    }
    return 0;
}

/* buf 0: zeros */
static int write_bytes(exnode_t* n, uint64_t pos, const uint8_t* buf, uint64_t len) {
    while (len > 0) {
        uint64_t at;
        uint32_t run;
        int rc = map(n, pos, len > 0x40000000 ? 0x40000000 : (uint32_t)len, &at, &run);
        if (rc == 0) rc = buf ? dev_write(n->fs, at, buf, run) : write_zeros(n->fs, at, run);
        if (rc != 0) return rc;
        pos += run;
        if (buf) buf += run;
        len -= run;
    }
    return 0;
}

/* Free the clusters of a chain (or row) of n clusters from c on */
static int free_clusters(exfat_t* fs, uint32_t c, uint32_t n, int in_a_row) {
    if (n && c < fs->hint) fs->hint = c;
    if (in_a_row) return bitmap_mark(fs, c, n, 0);
    while (n > 0) { /* free pieces that are in a row at once */
        uint32_t start = c, len = 0, next = 0;
        int rc = 0;
        do {
            next = --n ? fat_next(fs, c, &rc) : 0;
            len++;
            if (rc != 0 || next != c + 1) break;
            c = next;
        } while (1);
        int r2 = bitmap_mark(fs, start, len, 0);
        if (rc != 0 || r2 != 0) return rc ? rc : r2;
        if (next == 0) return n ? -EIO : 0;
        c = next;
    }
    return 0;
}

/* Let the node have `keep` clusters. The entry on the disk must not claim more any more. */
static int shrink(exnode_t* n, uint32_t keep) {
    exfat_t* fs = n->fs;
    uint32_t cut, last, count = n->clusters - keep;
    if (n->clusters <= keep) return 0;
    int rc = find_cluster(n, keep, &cut);
    if (rc == 0 && keep > 0 && !n->in_a_row) {
        rc = find_cluster(n, keep - 1, &last);
        if (rc == 0) rc = fat_set(fs, last, END_OF_CHAIN);
    }
    if (rc != 0) return rc;
    n->clusters = keep;
    n->cur = 0;
    if (keep == 0) n->first = 0;
    return free_clusters(fs, cut, count, n->in_a_row);
}

static int grow(exnode_t* n, uint32_t total) {
    exfat_t* fs = n->fs;
    uint32_t before = n->clusters;
    int rc = 0;
    while (n->clusters < total) {
        uint32_t last = 0, start, got;
        if (n->clusters) rc = find_cluster(n, n->clusters - 1, &last);
        if (rc == 0) rc = alloc_run(fs, last ? last + 1 : 0, total - n->clusters, &start, &got);
        if (rc != 0) break;
        if (n->clusters == 0) {
            n->first = start;
            n->in_a_row = 1;
        } else if (!n->in_a_row || start != last + 1) {
            /* The new part first, then the link to it. A file in a row had no chain up to now. */
            rc = fat_chain(fs, start, got, END_OF_CHAIN);
            if (rc == 0) rc = n->in_a_row ? fat_chain(fs, n->first, n->clusters, start) : fat_set(fs, last, start);
            if (rc != 0) {
                bitmap_mark(fs, start, got, 0);
                break;
            }
            n->in_a_row = 0;
        }
        n->clusters += got;
        n->cur = 0;
    }
    if (rc != 0) shrink(n, before);
    return rc;
}

/* ---- names --------------------------------------------------------------- */

static uint16_t upper(const exfat_t* fs, uint16_t c) {
    const uint16_t* page = fs->upcase[c >> 8];
    return page ? page[c & 255] : c;
}

/* Returns the number of UTF-16 units or -errno */
static int from_utf8(const char* s, uint16_t* out) {
    const uint8_t* p = (const uint8_t*)s;
    int n = 0;
    while (*p) {
        uint32_t c = *p++, more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 9;
        if (more == 9) return -EINVAL;
        if (more) c &= 0x3F >> more;
        for (uint32_t i = 0; i < more; i++) {
            if ((*p & 0xC0) != 0x80) return -EINVAL;
            c = c << 6 | (*p++ & 0x3F);
        }
        if ((c >= 0xD800 && c < 0xE000) || c > 0x10FFFF || (more == 2 && c < 0x800) || (more == 3 && c < 0x10000)) return -EINVAL;
        if (n + (c > 0xFFFF) >= 255) return -ENAMETOOLONG;
        if (c > 0xFFFF) {
            out[n++] = (uint16_t)(0xD800 + ((c - 0x10000) >> 10));
            c = 0xDC00 + ((c - 0x10000) & 0x3FF);
        }
        out[n++] = (uint16_t)c;
    }
    return n;
}

/* 0 if the name cannot be shown */
static int to_utf8(const uint16_t* in, uint32_t len, char* out) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t c = in[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (in[++i] - 0xDC00U);
        else if (c >= 0xD800 && c < 0xE000) return 0;
        if (c < 0x20 || c == '/') return 0;
        if (n + 4 > NAME_MAX + (c < 0x80 ? 3U : c < 0x800 ? 2U : c < 0x10000 ? 1U : 0U)) return 0;
        if (c < 0x80) {
            out[n++] = (char)c;
            continue;
        }
        if (c < 0x800) {
            out[n++] = (char)(0xC0 | c >> 6);
        } else {
            if (c < 0x10000) {
                out[n++] = (char)(0xE0 | c >> 12);
            } else {
                out[n++] = (char)(0xF0 | c >> 18);
                out[n++] = (char)(0x80 | (c >> 12 & 63));
            }
            out[n++] = (char)(0x80 | (c >> 6 & 63));
        }
        out[n++] = (char)(0x80 | (c & 63));
    }
    out[n] = '\0';
    return n > 0 && !(out[0] == '.' && (n == 1 || (n == 2 && out[1] == '.')));
}

static uint16_t name_hash(const exfat_t* fs, const uint16_t* name, uint32_t len) {
    uint16_t h = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t c = upper(fs, name[i]);
        h = (uint16_t)((h >> 1 | h << 15) + (c & 255));
        h = (uint16_t)((h >> 1 | h << 15) + (c >> 8));
    }
    return h;
}

static uint16_t set_checksum(const uint8_t* set, uint32_t entries) {
    uint16_t sum = 0;
    for (uint32_t i = 0; i < entries * ENTRY; i++)
        if (i != 2 && i != 3) sum = (uint16_t)((sum >> 1 | sum << 15) + set[i]);
    return sum;
}

/* ---- times --------------------------------------------------------------- */

static uint32_t to_epoch(uint32_t t, uint32_t zone) {
    int y = 1980 + (int)(t >> 25), m = (int)(t >> 21 & 15), d = (int)(t >> 16 & 31);
    if (m < 1 || m > 12 || d < 1) return 0;
    if (m <= 2) { y--; m += 12; }
    int64_t days = 365LL * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + d - 1 - 719468;
    int64_t s = days * 86400 + (t >> 11 & 31) * 3600 + (t >> 5 & 63) * 60 + (t & 31) * 2;
    if (zone & 0x80) s -= ((int)((zone & 0x7F) ^ 0x40) - 0x40) * 900; /* 7 bits, signed, in 15 minutes */
    return s < 0 || s > 0xFFFFFFFFLL ? 0 : (uint32_t)s;
}

static uint32_t now(void) { return rtc_get_epoch(); }

/* As UTC. odd: the second that does not fit, in units of 10 ms */
static uint32_t from_epoch(uint32_t s, uint8_t* odd) {
    uint32_t days = s / 86400 + 719468, era = days / 146097, doe = days % 146097;
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
    if (y < 1980) { *odd = 0; return 1U << 21 | 1U << 16; }
    *odd = s % 2 ? 100 : 0;
    s %= 86400;
    return (y - 1980) << 25 | m << 21 | d << 16 | s / 3600 << 11 | s / 60 % 60 << 5 | s % 60 / 2;
}

/* ---- directory entries --------------------------------------------------- */

static uint32_t dir_entries(const exnode_t* d) { return (uint32_t)(d->size / ENTRY); }

static int entry_at(exnode_t* d, uint32_t i, uint64_t* at) {
    uint32_t run;
    return map(d, (uint64_t)i * ENTRY, ENTRY, at, &run);
}

static int read_entry(exnode_t* d, uint32_t i, uint8_t* e) {
    exfat_t* fs = d->fs;
    uint64_t at;
    int rc = entry_at(d, i, &at);
    if (rc != 0) return rc;
    if (fs->sector_at != at / 512 * 512) {
        fs->sector_at = ~0ULL;
        rc = block_read(fs->dev, at / 512 * 512, fs->sector, 512);
        if (rc != 0) return rc;
        fs->sector_at = at / 512 * 512;
    }
    memcpy(e, fs->sector + at % 512, ENTRY);
    return 0;
}

static int write_entry(exnode_t* d, uint32_t i, const uint8_t* e) {
    uint64_t at;
    int rc = entry_at(d, i, &at);
    return rc != 0 ? rc : dev_write(d->fs, at, e, ENTRY);
}

/*
 * Read the file at or after entry *index into fs->set and fs->name. *index becomes the
 * number of its first entry. Returns how many entries it has, 0 at the end, or -errno.
 */
static int next_set(exnode_t* d, uint32_t* index) {
    exfat_t* fs = d->fs;
    uint8_t* s = fs->set;
    uint32_t total = dir_entries(d);
    for (uint32_t i = *index; i < total; i++) {
        int rc = read_entry(d, i, s);
        if (rc != 0) return rc;
        if (s[0] == E_END) return 0;
        uint32_t n = s[1] + 1U;
        if (s[0] != E_FILE || n < 3 || n > MAX_SET || n > total - i) continue;
        for (uint32_t k = 1; k < n && rc == 0; k++) rc = read_entry(d, i + k, s + k * ENTRY);
        if (rc != 0) return rc;
        const uint8_t* stream = s + ENTRY;
        uint32_t len = stream[3], names = (len + 14) / 15;
        /* A damaged set is no file. Its other entries are skipped one by one. */
        if (stream[0] != E_STREAM || len == 0 || n < 2 + names || set_checksum(s, n) != le16(s + 2)) continue;
        uint32_t k = 0;
        for (; k < names; k++)
            if (s[(2 + k) * ENTRY] != E_NAME) break;
        if (k < names) continue;
        for (k = 0; k < len; k++) fs->name[k] = (uint16_t)le16(s + (2 + k / 15) * ENTRY + 2 + k % 15 * 2);
        fs->name_len = len;
        *index = i;
        return (int)n;
    }
    return 0;
}

/* Find a name. 1 with fs->set filled, 0, or -errno */
static int find_set(exnode_t* d, const char* name, uint32_t* index) {
    exfat_t* fs = d->fs;
    int len = from_utf8(name, fs->want);
    if (len == -EINVAL || len == 0) return 0;
    if (len < 0) return len;
    for (int i = 0; i < len; i++) fs->want[i] = upper(fs, fs->want[i]);
    int n;
    for (*index = 0; (n = next_set(d, index)) > 0; *index += (uint32_t)n) {
        if (fs->name_len != (uint32_t)len) continue;
        int i = 0;
        while (i < len && upper(fs, fs->name[i]) == fs->want[i]) i++;
        if (i == len) return 1;
    }
    return n;
}

static void set_time(uint8_t* set, uint32_t t) {
    uint8_t odd;
    put32(set + 12, from_epoch(t, &odd));
    put32(set + 16, from_epoch(t, &odd));
    set[21] = odd;
    set[23] = set[24] = 0x80; /* UTC */
}

static void set_stream(uint8_t* set, const exnode_t* n) {
    uint8_t* s = set + ENTRY;
    s[1] = (uint8_t)(1 | (n->first && n->in_a_row ? 2 : 0));
    put64(s + 8, n->is_dir ? n->size : n->valid);
    put32(s + 20, n->first);
    put64(s + 24, n->size);
}

/* Write the sizes, clusters and times of a node to its directory */
static int update_set(exnode_t* n) {
    exfat_t* fs = n->fs;
    if (!n->dir || n->gone) return 0;
    uint8_t* s = fs->set;
    int rc = read_entry(n->dir, n->index, s);
    if (rc != 0) return rc;
    uint32_t count = s[1] + 1U;
    if (s[0] != E_FILE || count < 3 || count > MAX_SET) return -EIO;
    for (uint32_t k = 1; k < count && rc == 0; k++) rc = read_entry(n->dir, n->index + k, s + k * ENTRY);
    if (rc != 0) return rc;
    set_stream(s, n);
    set_time(s, n->mtime);
    put16(s + 2, set_checksum(s, count));
    rc = write_entry(n->dir, n->index + 1, s + ENTRY);
    return rc != 0 ? rc : write_entry(n->dir, n->index, s);
}

/* Find room for `count` entries, and make the directory larger if there is none */
static int find_room(exnode_t* d, uint32_t count, uint32_t* index) {
    exfat_t* fs = d->fs;
    uint8_t e[ENTRY];
    uint32_t total = dir_entries(d), run = 0, i;
    int ended = 0;
    for (i = 0; i < total && run < count; i++) {
        if (!ended) {
            int rc = read_entry(d, i, e);
            if (rc != 0) return rc;
            if (e[0] == E_END) ended = 1;
        }
        run = ended || !(e[0] & 0x80) ? run + 1 : 0;
    }
    if (run < count) {
        if (d->size + cluster_size(fs) > MAX_DIR) return -ENOSPC;
        uint32_t had = d->clusters;
        int rc = grow(d, had + 1); /* a cluster has at least 16 entries... */
        if (rc == 0 && (count - run) * ENTRY > cluster_size(fs)) rc = grow(d, had + 2); /* ...and a set up to 19 */
        uint64_t old = d->size;
        if (rc == 0) rc = write_bytes(d, old, 0, (uint64_t)(d->clusters - had) << fs->shift);
        if (rc == 0) {
            d->size = d->valid = (uint64_t)d->clusters << fs->shift;
            rc = update_set(d);
        }
        if (rc != 0) {
            d->size = d->valid = old;
            shrink(d, had);
            return rc;
        }
        i = total + (count - run);
        ended = 0; /* what follows is zero now */
    }
    *index = i - count;
    /* The entry behind the old end is not looked at now, but will be when we have used up the end */
    if (ended && i < dir_entries(d)) {
        int rc = read_entry(d, i, e);
        if (rc == 0 && e[0] != E_END) {
            memset(e, 0, sizeof(e));
            rc = write_entry(d, i, e);
        }
        return rc;
    }
    return 0;
}

/* Put fs->set into a directory under a new name */
static int add_set(exnode_t* d, const uint16_t* name, uint32_t len, uint8_t* set, uint32_t* index) {
    exfat_t* fs = d->fs;
    uint32_t count = 2 + (len + 14) / 15;
    int rc = find_room(d, count, index); /* uses fs->set, so `set` is the caller's */
    if (rc != 0) return rc;
    set[1] = (uint8_t)(count - 1);
    set[ENTRY + 3] = (uint8_t)len;
    put16(set + ENTRY + 4, name_hash(fs, name, len));
    memset(set + 2 * ENTRY, 0, (count - 2) * ENTRY);
    for (uint32_t k = 2; k < count; k++) set[k * ENTRY] = E_NAME;
    for (uint32_t i = 0; i < len; i++) put16(set + (2 + i / 15) * ENTRY + 2 + i % 15 * 2, name[i]);
    put16(set + 2, set_checksum(set, count));
    for (uint32_t k = count; k-- > 0 && rc == 0;) rc = write_entry(d, *index + k, set + k * ENTRY); /* the file entry last */
    return rc;
}

static int remove_set(exnode_t* d, uint32_t index) {
    uint8_t e[ENTRY];
    int rc = read_entry(d, index, e);
    uint32_t count = e[1] + 1U;
    if (rc == 0 && (e[0] != E_FILE || count > MAX_SET)) rc = -EIO;
    for (uint32_t k = 0; k < count && rc == 0; k++) {
        if (k) rc = read_entry(d, index + k, e);
        e[0] &= 0x7F;
        if (rc == 0) rc = write_entry(d, index + k, e);
    }
    return rc;
}

/* ---- nodes --------------------------------------------------------------- */

static void node_unlink(exnode_t* n) {
    if (n->next) n->next->prev = n->prev;
    if (n->prev) n->prev->next = n->next;
    else if (n->fs->nodes == n) n->fs->nodes = n->next;
    n->next = n->prev = 0;
}

static void node_put(exnode_t* n) {
    while (n && --n->refs == 0) {
        exnode_t* dir = n->dir;
        if (n->gone) shrink(n, 0); /* deleted while open: only now the clusters are free */
        else node_unlink(n);
        kfree(n);
        n = dir;
    }
}

/* Make a node from fs->set, or take the one that exists */
static int get_node(exnode_t* d, uint32_t index, exnode_t** out) {
    exfat_t* fs = d->fs;
    for (exnode_t* n = fs->nodes; n; n = n->next)
        if (n->dir == d && n->index == index) {
            n->refs++;
            *out = n;
            return 0;
        }
    const uint8_t *s = fs->set, *t = s + ENTRY;
    exnode_t* n = kmalloc(sizeof(*n));
    if (!n) return -ENOMEM;
    memset(n, 0, sizeof(*n));
    n->fs = fs;
    n->index = index;
    n->refs = 1;
    n->attr = le16(s + 4);
    n->is_dir = (n->attr & ATTR_DIR) != 0;
    n->ctime = to_epoch(le32(s + 8), s[22]) + s[20] / 100;
    n->mtime = to_epoch(le32(s + 12), s[23]) + s[21] / 100;
    n->size = le64(t + 24);
    n->valid = n->is_dir ? n->size : le64(t + 8);
    n->in_a_row = (t[1] & 2) != 0;
    uint64_t clusters = (n->size >> fs->shift) + ((n->size & (cluster_size(fs) - 1)) != 0);
    int rc = 0;
    if (n->size > 0) {
        n->first = le32(t + 20);
        if (clusters > fs->cluster_count || !is_cluster(fs, n->first) || !(t[1] & 1) || n->valid > n->size) rc = -EIO;
        else if (n->in_a_row && clusters > fs->cluster_count - (n->first - 2)) rc = -EIO;
        else if (n->is_dir ? n->size > MAX_DIR || n->size % ENTRY : n->size > 0xFFFFFFFFULL) rc = n->is_dir ? -EIO : -EOVERFLOW;
        n->clusters = (uint32_t)clusters;
    }
    if (rc != 0) {
        kfree(n);
        return rc;
    }
    n->dir = d;
    d->refs++;
    n->next = fs->nodes;
    if (fs->nodes) fs->nodes->prev = n;
    fs->nodes = n;
    *out = n;
    return 0;
}

/* Give out the vnode of a node. Takes over the caller's reference to the node. */
static int node_vnode(exnode_t* n, vnode_t** out) {
    int live = 0;
    uint64_t f = irq_save();
    if (n->vn && n->vn->refcount > 0) { /* below 0 its cleanup is on the way */
        n->vn->refcount++;
        live = 1;
    }
    irq_restore(f);
    if (live) {
        *out = n->vn;
        node_put(n);
        return 0;
    }
    vnode_t* v = vnode_alloc(n->is_dir ? VNODE_DIR : VNODE_FILE, &exfat_ops, n);
    if (!v) {
        node_put(n);
        return -ENFILE;
    }
    v->size = n->is_dir ? 0 : (uint32_t)n->size;
    n->vn = v;
    n->fs->live++;
    *out = v;
    return 0;
}

static int exfat_cleanup(vnode_t* vn) {
    exnode_t* n = vn->fs_data;
    exfat_t* fs = n->fs;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    if (n->vn && n->vn->refcount <= 0) n->vn = 0; /* else there is a newer one */
    node_put(n);
    fs->live--;
    kmutex_unlock(&fs->lock);
    return 0;
}

/* 0 with a reference, -ENOENT, or an error */
static int find_node(exnode_t* d, const char* name, exnode_t** out) {
    uint32_t index;
    if (!d->is_dir) return -ENOTDIR;
    if (d->gone) return -ENOENT;
    int rc = find_set(d, name, &index);
    if (rc < 0) return rc;
    return rc == 0 ? -ENOENT : get_node(d, index, out);
}

/* ---- operations ---------------------------------------------------------- */

static exfat_t* lock(exnode_t* n) {
    kmutex_lock(&n->fs->lock);
    kmutex_begin_long_op(&n->fs->lock);
    return n->fs;
}

static int exfat_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    exnode_t *d = dir->fs_data, *n;
    exfat_t* fs = lock(d);
    int rc = find_node(d, name, &n);
    if (rc == 0) rc = node_vnode(n, out);
    kmutex_unlock(&fs->lock);
    return rc;
}

static int exfat_readdir(vnode_t* dir, uint64_t index64, struct dirent* e) {
    FS_POS32(index, index64, 0);
    exnode_t* d = dir->fs_data;
    if (!d->is_dir) return -ENOTDIR;
    if (index < 2) {
        e->d_name[0] = '.';
        e->d_name[1] = index ? '.' : '\0';
        e->d_name[2] = '\0';
        e->d_ino = 1;
        e->d_type = 2;
        e->d_size = 0;
        return 1;
    }
    exfat_t* fs = lock(d);
    /* The position is the number of the entry, so it stays right when files come and go */
    uint32_t at = index - 2;
    int n = 0;
    if (!d->gone)
        for (; (n = next_set(d, &at)) > 0; at += (uint32_t)n) {
            if (!to_utf8(fs->name, fs->name_len, e->d_name)) continue;
            uint64_t where = 0;
            entry_at(d, at, &where);
            e->d_ino = (uint32_t)(where / ENTRY);
            e->d_type = le16(fs->set + 4) & ATTR_DIR ? 2 : 1;
            e->d_size = e->d_type == 2 ? 0 : le32(fs->set + ENTRY + 24);
            n = (int)(at + (uint32_t)n + 2 - index);
            break;
        }
    kmutex_unlock(&fs->lock);
    return n;
}

static int exfat_read(vnode_t* vn, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    exnode_t* n = vn->fs_data;
    if (n->is_dir) return -EISDIR;
    exfat_t* fs = lock(n);
    int rc = 0;
    if (offset >= n->size) count = 0;
    else if (count > n->size - offset) count = (uint32_t)(n->size - offset);
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    uint32_t real = offset >= n->valid ? 0 : n->valid - offset < count ? (uint32_t)(n->valid - offset) : count;
    if (real) rc = read_bytes(n, offset, buf, real);
    if (rc == 0) memset(buf + real, 0, count - real);
    kmutex_unlock(&fs->lock);
    return rc != 0 ? rc : (int)count;
}

/* Change the size. New bytes read as zeros because `valid` stays. */
static int set_size(exnode_t* n, uint64_t size) {
    exfat_t* fs = n->fs;
    uint32_t clusters = (uint32_t)((size + cluster_size(fs) - 1) >> fs->shift);
    exnode_t old = *n;
    int rc = grow(n, clusters);
    if (rc != 0) return rc;
    n->size = size;
    if (n->valid > size) n->valid = size;
    n->mtime = now();
    if (clusters == 0) n->first = 0;
    rc = update_set(n);
    if (clusters == 0) n->first = old.first; /* shrink needs it */
    if (rc != 0) {
        n->size = old.size;
        n->valid = old.valid;
        shrink(n, old.clusters);
        return rc;
    }
    return shrink(n, clusters);
}

static int exfat_write(vnode_t* vn, uint64_t offset64, const uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, -EFBIG);
    exnode_t* n = vn->fs_data;
    if (n->is_dir) return -EISDIR;
    if (n->fs->read_only) return -EROFS;
    if (count == 0) return 0;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;
    if (offset == 0xFFFFFFFFU) return -EFBIG;
    if (count > 0xFFFFFFFFU - offset) count = 0xFFFFFFFFU - offset;
    exfat_t* fs = lock(n);
    uint64_t end = (uint64_t)offset + count, old = n->size;
    int rc = 0;
    if (end > n->size) {
        rc = set_size(n, end);
        if (rc == -ENOSPC) { /* write what fits into the clusters it has */
            uint64_t room = (uint64_t)n->clusters << fs->shift;
            if (room > offset && room < end) {
                end = room;
                count = (uint32_t)(room - offset);
                rc = end > n->size ? set_size(n, end) : 0;
            }
        }
    }
    if (rc == 0 && offset > n->valid) rc = write_bytes(n, n->valid, 0, offset - n->valid);
    if (rc == 0) rc = write_bytes(n, offset, buf, count);
    if (rc == 0) {
        if (end > n->valid) n->valid = end;
        n->mtime = now();
        rc = update_set(n);
    } else if (n->size > old) {
        set_size(n, old);
    }
    vn->size = (uint32_t)n->size;
    kmutex_unlock(&fs->lock);
    return rc != 0 ? rc : (int)count;
}

static int exfat_truncate(vnode_t* vn, uint64_t length64) {
    FS_POS32(length, length64, -EFBIG);
    exnode_t* n = vn->fs_data;
    if (n->is_dir) return -EISDIR;
    if (n->fs->read_only) return -EROFS;
    exfat_t* fs = lock(n);
    int rc = set_size(n, length);
    vn->size = (uint32_t)n->size;
    kmutex_unlock(&fs->lock);
    return rc;
}

static int check_name(const char* name) {
    static const char bad[] = "\"*/:<>?\\|";
    uint32_t n = 0;
    for (; name[n]; n++) {
        if ((uint8_t)name[n] < 0x20) return -EINVAL;
        for (const char* b = bad; *b; b++) if (name[n] == *b) return -EINVAL;
    }
    /* Windows drops spaces and dots at the end */
    return n == 0 || name[n - 1] == '.' || name[n - 1] == ' ' ? -EINVAL : 0;
}

static int make(vnode_t* dir, const char* name, int is_dir, vnode_t** out) {
    exnode_t *d = dir->fs_data, *n;
    if (d->fs->read_only) return -EROFS;
    int rc = check_name(name);
    if (rc != 0) return rc;
    exfat_t* fs = lock(d);
    uint8_t* set = kmalloc(MAX_SET * ENTRY + 512);
    uint16_t* wide = (uint16_t*)(set + MAX_SET * ENTRY);
    if (!set) { rc = -ENOMEM; goto out; }
    rc = find_node(d, name, &n);
    if (rc == 0) {
        node_put(n);
        rc = -EEXIST;
    }
    if (rc != -ENOENT || d->gone) goto out;
    int len = from_utf8(name, wide);
    if (len < 0) { rc = len; goto out; }

    exnode_t t;
    memset(&t, 0, sizeof(t));
    t.fs = fs;
    t.is_dir = is_dir;
    if (is_dir) {
        rc = grow(&t, 1);
        if (rc != 0) goto out;
        t.size = cluster_size(fs);
        rc = write_bytes(&t, 0, 0, t.size);
    } else {
        rc = 0;
    }
    memset(set, 0, 2 * ENTRY);
    set[0] = E_FILE;
    set[ENTRY] = E_STREAM;
    put16(set + 4, is_dir ? ATTR_DIR : ATTR_ARCHIVE);
    set_time(set, now());
    memcpy(set + 8, set + 12, 4); /* created */
    set[20] = set[21];
    set[22] = 0x80;
    set_stream(set, &t);
    uint32_t index;
    if (rc == 0) rc = add_set(d, wide, (uint32_t)len, set, &index);
    if (rc != 0) {
        if (is_dir) shrink(&t, 0);
        goto out;
    }
    memcpy(fs->set, set, 2 * ENTRY);
    rc = get_node(d, index, &n);
    if (rc == 0) rc = node_vnode(n, out);
out:
    kmutex_unlock(&fs->lock);
    kfree(set);
    return rc;
}

static int exfat_create(vnode_t* dir, const char* name, vnode_t** out) { return make(dir, name, 0, out); }
static int exfat_mkdir(vnode_t* dir, const char* name, vnode_t** out) { return make(dir, name, 1, out); }

static int check_empty(exnode_t* n) {
    uint32_t index = 0;
    int rc = next_set(n, &index);
    return rc > 0 ? -ENOTEMPTY : rc;
}

/* The entry of the node is no longer valid. The last user frees the clusters. */
static void node_gone(exnode_t* n) {
    node_unlink(n);
    n->gone = 1;
}

static int remove_node(vnode_t* dir, const char* name, int is_dir) {
    exnode_t *d = dir->fs_data, *n;
    if (d->fs->read_only) return -EROFS;
    exfat_t* fs = lock(d);
    int rc = find_node(d, name, &n);
    if (rc == 0) {
        if (n->is_dir != is_dir) rc = is_dir ? -ENOTDIR : -EISDIR;
        else if (is_dir) rc = check_empty(n);
        if (rc == 0) rc = remove_set(d, n->index);
        if (rc == 0) node_gone(n);
        node_put(n);
    }
    kmutex_unlock(&fs->lock);
    return rc;
}

static int exfat_unlink(vnode_t* dir, const char* name) { return remove_node(dir, name, 0); }
static int exfat_rmdir(vnode_t* dir, const char* name) { return remove_node(dir, name, 1); }

static int exfat_rename(vnode_t* old_dir, const char* old_name, vnode_t* new_dir, const char* new_name) {
    exnode_t *od = old_dir->fs_data, *nd = new_dir->fs_data, *s, *t = 0;
    if (new_dir->ops != &exfat_ops || nd->fs != od->fs) return -EXDEV;
    if (od->fs->read_only) return -EROFS;
    int rc = check_name(new_name);
    if (rc != 0) return rc;
    exfat_t* fs = lock(od);
    uint8_t* set = 0;
    rc = find_node(od, old_name, &s);
    if (rc != 0) goto out;
    for (exnode_t* p = nd; p && s->is_dir; p = p->dir)
        if (p == s) { rc = -EINVAL; goto put; }
    rc = find_node(nd, new_name, &t);
    if (rc != 0 && (rc != -ENOENT || nd->gone)) goto put;
    rc = 0;
    if (t && t != s) {
        if (s->is_dir != t->is_dir) rc = s->is_dir ? -ENOTDIR : -EISDIR;
        else if (t->is_dir) rc = check_empty(t);
        if (rc != 0) goto put;
    }
    set = kmalloc(MAX_SET * ENTRY + 512);
    if (!set) { rc = -ENOMEM; goto put; }
    uint16_t* wide = (uint16_t*)(set + MAX_SET * ENTRY);
    int len = from_utf8(new_name, wide);
    if (len < 0) { rc = len; goto put; }
    rc = read_entry(od, s->index, set);
    if (rc == 0) rc = read_entry(od, s->index + 1, set + ENTRY);
    /* The new entry first: after a crash the file has two names, but it is not lost */
    uint32_t index;
    if (rc == 0) rc = add_set(nd, wide, (uint32_t)len, set, &index);
    if (rc == 0) rc = remove_set(od, s->index);
    if (rc != 0) goto put;
    s->index = index;
    if (s->dir != nd) {
        exnode_t* old = s->dir;
        nd->refs++;
        s->dir = nd;
        node_put(old);
    }
    if (t && t != s) {
        rc = remove_set(nd, t->index);
        if (rc == 0) node_gone(t);
    }
put:
    node_put(s);
    if (t) node_put(t);
out:
    kmutex_unlock(&fs->lock);
    kfree(set);
    return rc;
}

static int exfat_stat(vnode_t* vn, struct stat* st) {
    exnode_t* n = vn->fs_data;
    exfat_t* fs = lock(n);
    uint64_t at = 0;
    memset(st, 0, sizeof(*st));
    if (n->dir && !n->gone) entry_at(n->dir, n->index, &at);
    st->st_ino = at ? (uint32_t)(at / ENTRY) : 1;
    st->st_mode = (n->is_dir ? S_IFDIR | 0755 : S_IFREG | 0755) & ~(n->attr & ATTR_RO ? 0222U : 0U);
    st->st_nlink = 1;
    st->st_size = n->is_dir ? 0 : (uint32_t)n->size;
    st->st_blksize = cluster_size(fs) > 65536 ? 65536 : cluster_size(fs);
    st->st_blocks = (uint32_t)(((uint64_t)n->clusters << fs->shift) / 512);
    st->st_atime = st->st_mtime = n->mtime;
    st->st_ctime = n->ctime;
    kmutex_unlock(&fs->lock);
    return 0;
}

static const struct fs_ops exfat_ops = {
    .lookup = exfat_lookup, .read = exfat_read, .write = exfat_write, .create = exfat_create, .mkdir = exfat_mkdir,
    .unlink = exfat_unlink, .rmdir = exfat_rmdir, .rename = exfat_rename, .readdir = exfat_readdir,
    .truncate = exfat_truncate, .stat = exfat_stat, .cleanup = exfat_cleanup,
};

/* ---- mount --------------------------------------------------------------- */

static int exfat_probe(block_device_t* dev) {
    char b[11];
    return block_read(dev, 0, b, 11) == 0 && memcmp(b + 3, "EXFAT   ", 8) == 0;
}

/* The up-case table: 16-bit values for characters from 0 on; 0xFFFF n skips n characters that stay as they are */
static int load_upcase(exfat_t* fs, uint32_t first, uint64_t size, uint32_t checksum) {
    if (size < 2 || size > 131072 || size % 2) return -EIO;
    exnode_t f;
    memset(&f, 0, sizeof(f));
    f.fs = fs;
    f.first = first;
    f.size = size;
    f.clusters = (uint32_t)((size + cluster_size(fs) - 1) >> fs->shift);
    if (!is_cluster(fs, first) || f.clusters > fs->cluster_count) return -EIO;
    uint32_t sum = 0, c = 0;
    int skip = 0;
    for (uint32_t pos = 0; pos < size; pos += 512) {
        uint32_t n = size - pos < 512 ? (uint32_t)(size - pos) : 512;
        int rc = read_bytes(&f, pos, fs->work, n);
        if (rc != 0) return rc;
        for (uint32_t i = 0; i < n; i++) sum = (sum >> 1 | sum << 31) + fs->work[i];
        for (uint32_t i = 0; i < n; i += 2) {
            uint16_t v = (uint16_t)le16(fs->work + i);
            if (skip) {
                c += v;
                skip = 0;
            } else if (v == 0xFFFF) {
                skip = 1;
            } else if (c > 0xFFFF) {
                return -EIO;
            } else {
                uint16_t** page = &fs->upcase[c >> 8];
                if (v != c && !*page) {
                    *page = kmalloc(256 * sizeof(uint16_t));
                    if (!*page) return -ENOMEM;
                    for (uint32_t k = 0; k < 256; k++) (*page)[k] = (uint16_t)((c & 0xFF00) + k);
                }
                if (v != c) (*page)[c & 255] = v;
                c++;
            }
        }
    }
    return sum == checksum ? 0 : -EIO;
}

/* Find the bitmap and the up-case table in the root directory */
static int load_root(exfat_t* fs) {
    exnode_t* root = fs->root;
    uint8_t e[ENTRY];
    int have_bitmap = 0, have_upcase = 0, rc;
    for (uint32_t i = 0; i < dir_entries(root) && !(have_bitmap && have_upcase); i++) {
        rc = read_entry(root, i, e);
        if (rc != 0) return rc;
        if (e[0] == E_END) break;
        uint32_t first = le32(e + 20);
        uint64_t size = le64(e + 24);
        if (e[0] == E_BITMAP && !(e[1] & 1) && !have_bitmap) {
            if (!is_cluster(fs, first) || size < (fs->cluster_count + 7) / 8) return -EIO;
            have_bitmap = 1;
            fs->bitmap = cluster_at(fs, first);
            uint32_t n = (uint32_t)(((fs->cluster_count + 7) / 8 + cluster_size(fs) - 1) >> fs->shift);
            for (uint32_t c = first; --n > 0; c++)
                if (fat_next(fs, c, &rc) != c + 1) {
                    kprintf("[exfat] the allocation bitmap is in pieces, mounting read-only\n");
                    fs->read_only = 1;
                    break;
                }
        } else if (e[0] == E_UPCASE && !have_upcase) {
            rc = load_upcase(fs, first, size, le32(e + 4));
            if (rc == -ENOMEM) return rc;
            have_upcase = rc == 0;
            if (rc != 0) break;
        }
    }
    if (!have_bitmap) return -EIO;
    if (!have_upcase) { /* names can still be read */
        kprintf("[exfat] the up-case table is damaged, mounting read-only\n");
        fs->read_only = 1;
    }
    return 0;
}

static void free_fs(exfat_t* fs) {
    for (int i = 0; i < 256; i++) kfree(fs->upcase[i]);
    if (fs->root) kfree(fs->root);
    kmutex_destroy(&fs->lock);
    kfree(fs);
}

/* Sector 11 repeats a checksum of the 11 sectors before it */
static int check_boot(exfat_t* fs, uint32_t sector) {
    uint32_t sum = 0;
    for (uint32_t pos = 0; pos < sector * 11; pos += 512) {
        int rc = block_read(fs->dev, pos, fs->work, 512);
        if (rc != 0) return rc;
        for (uint32_t i = 0; i < 512; i++)
            if (pos || (i != 106 && i != 107 && i != 112)) sum = (sum >> 1 | sum << 31) + fs->work[i];
    }
    int rc = block_read(fs->dev, sector * 11, fs->work, 4);
    return rc != 0 ? rc : le32(fs->work) == sum ? 0 : -EINVAL;
}

static int exfat_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    (void)options;
    if (!exfat_probe(dev)) return -EINVAL;
    exfat_t* fs = kmalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(*fs));
    kmutex_init(&fs->lock, "exfat");
    fs->dev = dev;
    fs->read_only = read_only;
    fs->sector_at = ~0ULL;
    uint8_t* b = fs->sector;
    int rc = block_read(dev, 0, b, 512);
    if (rc != 0) goto fail;
    uint32_t sector = b[108], per_cluster = b[109];
    uint64_t length = le64(b + 72), fat = le32(b + 80), fat_len = le32(b + 84), heap = le32(b + 88), max;
    fs->cluster_count = le32(b + 92);
    rc = -EINVAL;
    if (b[510] != 0x55 || b[511] != 0xAA || sector < 9 || sector > 12 || per_cluster > 25 - sector) goto fail;
    max = dev->sectors >> (sector - 9);
    if (length > max || heap >= length || fat < 24 || fat + fat_len > heap || b[110] < 1 || b[110] > 2) goto fail;
    if (fs->cluster_count == 0 || fs->cluster_count > 0xFFFFFFF5U || fs->cluster_count > (length - heap) >> per_cluster) goto fail;
    if (((uint64_t)fs->cluster_count + 2) * 4 > fat_len << sector) goto fail;
    if (b[105] != 1) { /* major version */
        kprintf("[exfat] version %u is not supported\n", b[105]);
        rc = -EOPNOTSUPP;
        goto fail;
    }
    rc = check_boot(fs, 1U << sector);
    if (rc != 0) goto fail;
    fs->shift = sector + per_cluster;
    fs->fat = fat << sector;
    fs->heap = heap << sector;
    fs->flags = (uint16_t)le16(b + 106);
    if (b[110] == 2) {
        if (fs->flags & 1) fs->fat += fat_len << sector; /* the second one is active */
        fs->read_only = 1; /* both would have to be kept up to date */
    }

    /* The root directory has no entry with its size, so count its clusters */
    exnode_t* r = kmalloc(sizeof(*r));
    rc = -ENOMEM;
    if (!r) goto fail;
    memset(r, 0, sizeof(*r));
    fs->root = r;
    r->fs = fs;
    r->is_dir = 1;
    r->refs = 2; /* the mount and the vnode */
    r->first = le32(b + 96);
    rc = -EINVAL;
    if (!is_cluster(fs, r->first)) goto fail;
    for (uint32_t c = r->first; c != 0;) {
        r->clusters++;
        r->size += cluster_size(fs);
        c = fat_next(fs, c, &rc);
        if (rc != 0) goto fail;
        rc = -EIO;
        if (r->size > MAX_DIR || r->clusters > fs->cluster_count) goto fail; /* a loop */
    }
    rc = load_root(fs);
    if (rc != 0) goto fail;
    rc = node_vnode(r, root);
    if (rc != 0) goto fail;
    *state = fs;
    return 0;
fail:
    free_fs(fs);
    return rc;
}

/* Everything is on its way to the disk already; say that it is consistent */
static int exfat_sync(void* state) {
    exfat_t* fs = state;
    int rc = 0;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    if (fs->marked) {
        uint8_t b[2];
        rc = block_flush(fs->dev);
        put16(b, fs->flags); /* a volume that was dirty before stays so */
        if (rc == 0) rc = block_write(fs->dev, 106, b, 2);
        if (rc == 0) fs->marked = 0;
    }
    kmutex_unlock(&fs->lock);
    return rc;
}

static int exfat_unmount(void* state, vnode_t* root) {
    exfat_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    exfat_sync(fs);
    free_fs(fs);
    return 0;
}

static filesystem_t exfat_filesystem = {
    .name = "exfat", .needs_device = 1, .can_write = 1,
    .probe = exfat_probe, .mount = exfat_mount, .sync = exfat_sync, .unmount = exfat_unmount,
};
FILESYSTEM(exfat_filesystem);
