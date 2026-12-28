#include "ext.h"
#include "rtc.h"

uint32_t ext_now(void) {
    return rtc_get_epoch();
}

/* ---- the inode table ----------------------------------------------------- */

static int inode_offset(ext_fs_t* fs, uint32_t ino, uint64_t* off) {
    if (ino == 0 || ino > fs->sb->inodes_count) return -EIO;
    ext_group_t gd;
    int rc = ext_group_read(fs, (ino - 1) / fs->ipg, &gd);
    if (rc != 0) return rc;
    if ((fs->sb->ro_compat & 0x410) && (gd.flags & 1)) return -EIO; /* a group without any inode in use */
    uint64_t table = gd.inode_table | (uint64_t)gd.inode_table_hi << 32;
    uint64_t at = (uint64_t)((ino - 1) % fs->ipg) * fs->inode_size;
    if (!ext_block_ok(fs, table, 1) || !ext_block_ok(fs, table + at / fs->bs, 1)) return -EIO;
    *off = table * fs->bs + at;
    return 0;
}

static uint32_t raw_length(const ext_fs_t* fs) {
    return fs->inode_size < sizeof(ext_raw_inode_t) ? fs->inode_size : sizeof(ext_raw_inode_t);
}

static uint32_t inode_seed(const ext_inode_t* ei) {
    uint32_t gen = ei->raw.generation;
    return ext_crc32c(ext_crc32c(ei->fs->csum_seed, &ei->ino, 4), &gen, 4);
}

/* The checksum covers the whole inode, with zeros in place of the checksum itself */
static int inode_csum_ok(ext_inode_t* ei, uint64_t off) {
    ext_fs_t* fs = ei->fs;
    int rc = block_read(fs->dev, off, fs->buf, fs->inode_size);
    if (rc != 0) return rc;
    ext_raw_inode_t* r = (ext_raw_inode_t*)fs->buf;
    uint32_t have = r->checksum, mask = 0xFFFF;
    r->checksum = 0;
    if (fs->inode_size > 128 && r->extra_isize >= 4) {
        have |= (uint32_t)r->checksum_high << 16;
        mask = ~0U;
        r->checksum_high = 0;
    }
    return (ext_crc32c(inode_seed(ei), fs->buf, fs->inode_size) & mask) == have ? 0 : -EIO;
}

int ext_iwrite(ext_inode_t* ei) {
    ext_fs_t* fs = ei->fs;
    if (fs->ro) return -EROFS;
    uint64_t off;
    int rc = inode_offset(fs, ei->ino, &off);
    return rc != 0 ? rc : block_write(fs->dev, off, &ei->raw, raw_length(fs));
}

static ext_inode_t* new_inode(ext_fs_t* fs, uint32_t ino) {
    ext_inode_t* ei = kmalloc(sizeof(*ei));
    if (!ei) return 0;
    memset(ei, 0, sizeof(*ei));
    ei->fs = fs;
    ei->ino = ino;
    ei->refs = 1;
    return ei;
}

static void list_inode(ext_inode_t* ei) {
    ei->next = ei->fs->inodes;
    ei->fs->inodes = ei;
}

/* Get an inode. Every inode exists once in memory, so all its vnodes agree. */
int ext_iget(ext_fs_t* fs, uint32_t ino, ext_inode_t** out) {
    for (ext_inode_t* i = fs->inodes; i; i = i->next)
        if (i->ino == ino) {
            i->refs++;
            *out = i;
            return 0;
        }
    if (ino != EXT_ROOT_INO && ino < fs->first_ino) return -EIO; /* journal and the like */
    uint64_t off;
    int rc = inode_offset(fs, ino, &off);
    if (rc != 0) return rc;
    ext_inode_t* ei = new_inode(fs, ino);
    if (!ei) return -ENOMEM;
    rc = block_read(fs->dev, off, &ei->raw, raw_length(fs));
    if (rc == 0 && fs->csum) rc = inode_csum_ok(ei, off);
    if (rc != 0) goto bad;
    rc = -EIO;
    uint32_t mode = ei->raw.mode;
    if (ei->raw.links == 0) goto bad; /* deleted, yet something names it */
    if (S_ISREG(mode)) {
        ei->too_large = ei->raw.size_high != 0;
        ei->size = ei->too_large ? EXT_MAX_SIZE : ei->raw.size;
    } else if (S_ISDIR(mode)) {
        ei->size = ei->raw.size - ei->raw.size % fs->bs;
        if (ei->size / fs->bs > fs->blocks) goto bad;
    } else if (S_ISLNK(mode)) {
        ei->size = ei->raw.size;
    } else if (!S_ISCHR(mode) && !S_ISBLK(mode) && !S_ISFIFO(mode) && !S_ISSOCK(mode)) {
        goto bad;
    }
    list_inode(ei);
    *out = ei;
    return 0;
bad:
    if (rc == -EIO) ext_damaged(fs, "inode");
    kfree(ei);
    return rc;
}

/* Type, permissions and size without the cost of ext_iget */
int ext_peek(ext_fs_t* fs, uint32_t ino, uint32_t* mode, uint32_t* size) {
    uint64_t off;
    uint32_t head[2];
    int rc = inode_offset(fs, ino, &off);
    if (rc == 0) rc = block_read(fs->dev, off, head, sizeof(head));
    if (rc != 0) return rc;
    *mode = head[0] & 0xFFFF;
    *size = head[1];
    return 0;
}

static void set_time(uint32_t* sec, uint32_t* extra, uint32_t now) {
    *sec = now;
    *extra = now >> 31; /* seconds are signed; this bit continues them after 2038 */
}

void ext_touch(ext_inode_t* ei, int modified) {
    uint32_t now = ext_now(), sec, extra;
    int wide = ei->fs->inode_size > 128 && ei->raw.extra_isize >= 24;
    set_time(&sec, &extra, now);
    ei->raw.ctime = sec;
    if (wide) ei->raw.ctime_extra = extra;
    if (modified) {
        ei->raw.mtime = sec;
        if (wide) ei->raw.mtime_extra = extra;
    }
}

void ext_set_size(ext_inode_t* ei, uint32_t size) {
    ext_super_t* sb = ei->fs->sb;
    ei->size = size;
    ei->raw.size = size;
    if (S_ISREG(ei->raw.mode)) {
        ei->raw.size_high = 0;
        if (ei->vn) ei->vn->size = size;
        if (size > 0x7FFFFFFF && !(sb->ro_compat & EXT_RO_LARGE_FILE)) {
            sb->ro_compat |= EXT_RO_LARGE_FILE;
            ext_write_super(ei->fs);
        }
    }
}

/* A new inode for dir. It has no links yet: ext_iput deletes it unless the caller adds one. */
int ext_inew(ext_inode_t* dir, uint32_t mode, ext_inode_t** out) {
    ext_fs_t* fs = dir->fs;
    uint32_t ino;
    int rc = ext_alloc_inode(fs, dir->ino, S_ISDIR(mode), &ino);
    if (rc != 0) return rc;
    uint64_t off;
    ext_inode_t* ei = new_inode(fs, ino);
    rc = ei ? inode_offset(fs, ino, &off) : -ENOMEM;
    if (rc == 0) {
        memset(fs->buf, 0, fs->inode_size);
        rc = block_write(fs->dev, off, fs->buf, fs->inode_size);
    }
    if (rc != 0) {
        kfree(ei);
        ext_free_inode(fs, ino, S_ISDIR(mode));
        return rc;
    }
    ei->raw.mode = (uint16_t)mode;
    if (fs->inode_size >= sizeof(ext_raw_inode_t)) ei->raw.extra_isize = sizeof(ext_raw_inode_t) - 128;
    ext_touch(ei, 1);
    ei->raw.atime = ei->raw.crtime = ei->raw.mtime;
    ei->raw.atime_extra = ei->raw.crtime_extra = ei->raw.mtime_extra;
    ei->raw.generation = ext_now() ^ ino << 12;
    list_inode(ei);
    *out = ei;
    return 0;
}

int ext_fast_symlink(const ext_inode_t* ei) {
    return S_ISLNK(ei->raw.mode) && ei->size < sizeof(ei->raw.block) && !(ei->raw.flags & EXT_FL_EXTENTS);
}

static int has_blocks(const ext_inode_t* ei) {
    return S_ISREG(ei->raw.mode) || S_ISDIR(ei->raw.mode) || (S_ISLNK(ei->raw.mode) && !ext_fast_symlink(ei));
}

/* ---- block mapping ------------------------------------------------------- */

typedef struct {
    uint16_t magic, entries, max, depth;
    uint32_t generation;
} __attribute__((packed)) extent_header_t;

typedef struct {
    uint32_t block;
    uint16_t len, start_hi;
    uint32_t start_lo;
} __attribute__((packed)) extent_t;

typedef struct {
    uint32_t block, leaf_lo;
    uint16_t leaf_hi, unused;
} __attribute__((packed)) extent_index_t;

static int map_extent(ext_inode_t* ei, uint32_t lb, uint32_t want, uint64_t* pb, uint32_t* run) {
    ext_fs_t* fs = ei->fs;
    if (lb < ei->ext_lb || lb - ei->ext_lb >= ei->ext_len) {
        const uint8_t* node = (const uint8_t*)&ei->raw + __builtin_offsetof(ext_raw_inode_t, block);
        uint32_t space = 60, limit = ~0U; /* limit: first block that another part of the tree covers */
        int depth = -1;
        for (;;) {
            const extent_header_t* h = (const extent_header_t*)node;
            /* The depth falls by one per step, so a tree with a loop ends */
            if (h->magic != 0xF30A || h->entries > h->max || 12U + h->max * 12U > space ||
                (depth < 0 ? h->depth > 5 : h->depth != depth)) return ext_damaged(fs, "extent tree");
            depth = h->depth;
            const extent_t* e = (const extent_t*)(node + 12);
            uint32_t i = 0;
            while (i < h->entries && e[i].block <= lb) i++; /* both kinds of entries start with the block */
            if (i < h->entries && e[i].block < limit) limit = e[i].block;
            if (i > 0 && depth == 0) {
                e += i - 1;
                uint32_t len = e->len > 32768 ? e->len - 32768U : e->len;
                if (lb - e->block < len) {
                    uint64_t start = e->start_lo | (uint64_t)e->start_hi << 32;
                    if (!ext_block_ok(fs, start, len)) return ext_damaged(fs, "extent");
                    ei->ext_lb = e->block;
                    ei->ext_len = len;
                    ei->ext_pb = e->len > 32768 ? 0 : start;
                    break;
                }
            }
            if (i == 0 || depth == 0) {
                *pb = 0;
                *run = limit - lb < want ? limit - lb : want;
                return 0;
            }
            const extent_index_t* x = (const extent_index_t*)e + (i - 1);
            uint64_t child = x->leaf_lo | (uint64_t)x->leaf_hi << 32;
            if (!ext_block_ok(fs, child, 1)) return ext_damaged(fs, "extent index");
            int rc = block_read(fs->dev, child * fs->bs, fs->buf, fs->bs);
            if (rc != 0) return rc;
            node = fs->buf;
            space = fs->bs;
            depth--;
            if (fs->csum) {
                uint32_t len = 12U + ((const extent_header_t*)node)->max * 12U, have;
                if (len > fs->bs - 4) return ext_damaged(fs, "extent block");
                memcpy(&have, node + len, 4);
                if (ext_crc32c(inode_seed(ei), node, len) != have) return ext_damaged(fs, "extent block checksum");
            }
        }
    }
    uint32_t skip = lb - ei->ext_lb, left = ei->ext_len - skip;
    *pb = ei->ext_pb ? ei->ext_pb + skip : 0;
    *run = left < want ? left : want;
    return 0;
}

/* Which tree a block belongs to: 1 to 3 levels of tables. rel is the block inside it, span its size. */
static int find_tree(const ext_fs_t* fs, uint32_t lb, uint64_t* rel, uint64_t* span) {
    int level = 1;
    *rel = lb - 12;
    *span = fs->ptrs;
    while (*rel >= *span) {
        *rel -= *span;
        *span *= fs->ptrs;
        if (++level > 3) return -EFBIG;
    }
    return level;
}

/*
 * Where is block lb of the file? At most want blocks (at least 1) are looked at.
 * *pb is 0 for a hole. The run blocks from lb on are adjacent on the disk, or all holes.
 */
int ext_map(ext_inode_t* ei, uint32_t lb, uint32_t want, uint64_t* pb, uint32_t* run) {
    ext_fs_t* fs = ei->fs;
    if (ei->raw.flags & EXT_FL_EXTENTS) return map_extent(ei, lb, want, pb, run);
    uint32_t p[32], n = want < 32 ? want : 32;
    p[0] = 0;
    if (lb < 12) {
        if (n > 12 - lb) n = 12 - lb;
        for (uint32_t i = 0; i < n; i++) p[i] = ei->raw.block[lb + i];
    } else {
        uint64_t rel, span;
        int level = find_tree(fs, lb, &rel, &span);
        if (level < 0) return level;
        uint32_t table = ei->raw.block[11 + level];
        for (;; level--) {
            if (table == 0) {
                *pb = 0;
                *run = span - rel < want ? (uint32_t)(span - rel) : want;
                return 0;
            }
            if (!ext_block_ok(fs, table, 1)) return ext_damaged(fs, "block pointer");
            span /= fs->ptrs;
            uint32_t idx = (uint32_t)(rel / span);
            rel %= span;
            if (level == 1 && n > fs->ptrs - idx) n = fs->ptrs - idx;
            int rc = block_read(fs->dev, (uint64_t)table * fs->bs + idx * 4, level == 1 ? p : &table, level == 1 ? n * 4 : 4);
            if (rc != 0) return rc;
            if (level == 1) break;
        }
    }
    uint32_t i = 1;
    if (p[0] == 0) while (i < n && p[i] == 0) i++;
    else while (i < n && p[i] == p[0] + i) i++;
    if (p[0] && !ext_block_ok(fs, p[0], i)) return ext_damaged(fs, "block pointer");
    *pb = p[0];
    *run = i;
    return 0;
}

/* A damaged file must not make us write over the metadata of the disk */
static int check_target(ext_fs_t* fs, uint64_t pb, uint32_t n) {
    while (n > 0) {
        uint32_t left = fs->bpg - ((uint32_t)pb - fs->first_data) % fs->bpg;
        uint32_t now = left < n ? left : n;
        int rc = ext_is_metadata(fs, (uint32_t)pb, now);
        if (rc < 0) return rc;
        if (rc > 0) return ext_damaged(fs, "file uses metadata blocks");
        pb += now;
        n -= now;
    }
    return 0;
}

static uint32_t goal_for(ext_inode_t* ei, uint32_t lb) {
    if (ei->goal) return ei->goal;
    uint64_t pb;
    uint32_t run;
    if (lb > 0 && ext_map(ei, lb - 1, 1, &pb, &run) == 0 && pb) return (uint32_t)pb + 1;
    return ext_group_start(ei->fs, (ei->ino - 1) / ei->fs->ipg);
}

/* An empty table of block pointers. Zeros first: old contents would look like pointers. */
static int new_table(ext_inode_t* ei, uint32_t* table) {
    ext_fs_t* fs = ei->fs;
    uint32_t n;
    int rc = ext_alloc_blocks(ei, goal_for(ei, 0), 1, table, &n);
    if (rc != 0) return rc;
    ei->goal = *table + 1;
    memset(fs->buf, 0, fs->bs);
    rc = block_write(fs->dev, (uint64_t)*table * fs->bs, fs->buf, fs->bs);
    if (rc == 0) rc = ext_barrier(fs);
    if (rc != 0) {
        ext_free_blocks(fs, *table, 1);
        return rc;
    }
    ei->raw.blocks += fs->bs / 512;
    return 0;
}

/*
 * Point file blocks lb.. to disk blocks pb.. and count them. *done says how many of n
 * were set. Pointers in the inode itself reach the disk with the next ext_iwrite.
 */
static int set_pointers(ext_inode_t* ei, uint32_t lb, uint32_t pb, uint32_t n, uint32_t* done) {
    ext_fs_t* fs = ei->fs;
    *done = 0;
    if (lb < 12) {
        if (n > 12 - lb) n = 12 - lb;
        for (uint32_t i = 0; i < n; i++) ei->raw.block[lb + i] = pb + i;
    } else {
        uint64_t rel, span;
        int level = find_tree(fs, lb, &rel, &span);
        if (level < 0) return level;
        uint32_t table = ei->raw.block[11 + level];
        int rc;
        if (table == 0) {
            rc = new_table(ei, &table);
            if (rc != 0) return rc;
            ei->raw.block[11 + level] = table;
        }
        for (;; level--) {
            if (!ext_block_ok(fs, table, 1)) return ext_damaged(fs, "block pointer");
            rc = check_target(fs, table, 1);
            if (rc != 0) return rc;
            span /= fs->ptrs;
            uint32_t idx = (uint32_t)(rel / span), next;
            uint64_t at = (uint64_t)table * fs->bs + idx * 4;
            rel %= span;
            if (level == 1) {
                uint32_t p[32];
                if (n > 32) n = 32;
                if (n > fs->ptrs - idx) n = fs->ptrs - idx;
                for (uint32_t i = 0; i < n; i++) p[i] = pb + i;
                rc = block_write(fs->dev, at, p, n * 4);
                if (rc != 0) return rc;
                break;
            }
            rc = block_read(fs->dev, at, &next, 4);
            if (rc == 0 && next == 0) {
                rc = new_table(ei, &next);
                if (rc == 0) rc = block_write(fs->dev, at, &next, 4);
            }
            if (rc != 0) return rc;
            table = next;
        }
    }
    ei->raw.blocks += n * (fs->bs / 512);
    *done = n;
    return 0;
}

/* Point to n new blocks, or give the rest back */
static int link_blocks(ext_inode_t* ei, uint32_t lb, uint32_t pb, uint32_t n, uint32_t* linked) {
    *linked = 0;
    while (*linked < n) {
        uint32_t done;
        int rc = set_pointers(ei, lb + *linked, pb + *linked, n - *linked, &done);
        if (rc != 0) {
            ext_free_blocks(ei->fs, pb + *linked, n - *linked);
            return rc;
        }
        *linked += done;
    }
    return 0;
}

/* Add one whole block to a directory */
int ext_append_block(ext_inode_t* ei, const void* data) {
    ext_fs_t* fs = ei->fs;
    uint32_t lb = ei->size / fs->bs, run, pb, n;
    if (ei->size > 0x7FFFFFFF) return -ENOSPC;
    uint64_t old;
    int rc = ext_map(ei, lb, 1, &old, &run);
    if (rc != 0) return rc;
    if (old) { /* linked before a power cut, but not counted in the size */
        pb = (uint32_t)old;
        rc = check_target(fs, pb, 1);
    } else {
        rc = ext_alloc_blocks(ei, goal_for(ei, lb), 1, &pb, &n);
    }
    if (rc != 0) return rc;
    rc = block_write(fs->dev, (uint64_t)pb * fs->bs, data, fs->bs);
    if (rc == 0) rc = ext_barrier(fs);
    if (rc != 0) {
        if (!old) ext_free_blocks(fs, pb, 1);
        return rc;
    }
    if (!old) {
        ei->goal = pb + 1;
        rc = link_blocks(ei, lb, pb, 1, &n);
        if (rc != 0) {
            ext_iwrite(ei); /* it may have got a table */
            return rc;
        }
    }
    ext_set_size(ei, ei->size + fs->bs);
    return ext_iwrite(ei);
}

/* ---- file data ----------------------------------------------------------- */

int ext_read_data(ext_inode_t* ei, uint32_t off, uint8_t* dst, uint32_t count) {
    ext_fs_t* fs = ei->fs;
    if (ei->too_large) return -EFBIG;
    if (off >= ei->size) return 0;
    if (count > ei->size - off) count = ei->size - off;
    if (ext_fast_symlink(ei)) {
        memcpy(dst, (const uint8_t*)&ei->raw + __builtin_offsetof(ext_raw_inode_t, block) + off, count);
        return (int)count;
    }
    for (uint32_t done = 0; done < count;) {
        uint32_t at = off + done, skip = at % fs->bs, left = count - done, run;
        uint64_t pb;
        int rc = ext_map(ei, at / fs->bs, (skip + left + fs->bs - 1) / fs->bs, &pb, &run);
        uint32_t n = 0;
        if (rc == 0) {
            n = left < run * fs->bs - skip ? left : run * fs->bs - skip;
            if (pb) rc = block_read(fs->dev, pb * fs->bs + skip, dst + done, n);
            else memset(dst + done, 0, n);
        }
        if (rc != 0) return done ? (int)done : rc;
        done += n;
    }
    return (int)count;
}

/* Clear the rest of the last block, so that a growing file shows zeros there */
static int zero_tail(ext_inode_t* ei, uint32_t size) {
    ext_fs_t* fs = ei->fs;
    uint32_t skip = size % fs->bs, run;
    uint64_t pb;
    if (skip == 0) return 0;
    int rc = ext_map(ei, size / fs->bs, 1, &pb, &run);
    if (rc != 0 || pb == 0) return rc;
    rc = check_target(fs, pb, 1);
    if (rc != 0) return rc;
    memset(fs->buf, 0, fs->bs);
    return block_write(fs->dev, pb * fs->bs + skip, fs->buf, fs->bs - skip);
}

static uint32_t max_size(const ext_fs_t* fs) {
    return fs->sb->rev_level == 0 ? 0x7FFFFFFFU : EXT_MAX_SIZE; /* revision 0 cannot say "large file" */
}

/* count is at most a few hundred KB. Returns the bytes written, or -errno if there are none. */
int ext_write_data(ext_inode_t* ei, uint32_t off, const uint8_t* src, uint32_t count) {
    ext_fs_t* fs = ei->fs;
    if (count == 0) return 0;
    if (ei->too_large || off >= max_size(fs)) return -EFBIG;
    if (count > max_size(fs) - off) count = max_size(fs) - off;
    int rc = off > ei->size ? zero_tail(ei, ei->size) : 0;
    uint32_t done = 0;
    while (done < count && rc == 0) {
        uint32_t at = off + done, lb = at / fs->bs, skip = at % fs->bs, left = count - done, run, n;
        uint64_t pb;
        rc = ext_map(ei, lb, (skip + left + fs->bs - 1) / fs->bs, &pb, &run);
        if (rc != 0) break;
        int partial = skip != 0 || left < fs->bs;
        /* A block past the end, linked before a power cut, has old contents: write it whole */
        int stale = pb && partial && (uint64_t)lb * fs->bs >= ei->size;
        if (pb && !stale) {
            n = left < run * fs->bs - skip ? left : run * fs->bs - skip;
            rc = check_target(fs, pb, run);
            if (rc == 0) rc = block_write(fs->dev, pb * fs->bs + skip, src + done, n);
            if (rc == 0) done += n;
            continue;
        }
        uint32_t blocks = partial ? 1 : left / fs->bs < run ? left / fs->bs : run;
        if (pb) {
            rc = check_target(fs, pb, 1);
        } else {
            uint32_t got;
            rc = ext_alloc_blocks(ei, goal_for(ei, lb), blocks, &got, &blocks);
            pb = got;
        }
        if (rc != 0) break;
        if (partial) {
            n = left < fs->bs - skip ? left : fs->bs - skip;
            memset(fs->buf, 0, fs->bs);
            memcpy(fs->buf + skip, src + done, n);
            rc = block_write(fs->dev, pb * fs->bs, fs->buf, fs->bs);
        } else {
            n = blocks * fs->bs;
            rc = block_write(fs->dev, pb * fs->bs, src + done, n);
        }
        if (stale) {
            if (rc == 0) done += n;
            continue;
        }
        if (rc != 0) {
            ext_free_blocks(fs, (uint32_t)pb, blocks);
            break;
        }
        uint32_t linked;
        ei->goal = (uint32_t)pb + blocks;
        rc = link_blocks(ei, lb, (uint32_t)pb, blocks, &linked);
        done += linked == blocks ? n : linked * fs->bs;
    }
    if (done) {
        if (off + done > ei->size) ext_set_size(ei, off + done);
        ext_touch(ei, 1);
    }
    int wrc = ext_iwrite(ei); /* also after an error: a table may be new */
    if (done && wrc == 0) return (int)done;
    return rc != 0 ? rc : wrc;
}

/* ---- shrinking and deleting ---------------------------------------------- */

typedef struct {
    ext_fs_t* fs;
    uint32_t start, n;   /* adjacent blocks collected so far */
    uint32_t freed;
} freeing_t;

static int free_collected(freeing_t* f) {
    int rc = ext_free_blocks(f->fs, f->start, f->n);
    if (rc == 0) f->freed += f->n;
    f->n = 0;
    return rc;
}

/* Free a block, and what it points to if it is a table of the given level */
static int free_tree(freeing_t* f, uint32_t pb, int level) {
    ext_fs_t* fs = f->fs;
    if (pb == 0) return 0;
    if (level == 0) {
        if (f->n && pb == f->start + f->n) {
            f->n++;
            return 0;
        }
        int rc = free_collected(f);
        f->start = pb;
        f->n = 1;
        return rc;
    }
    if (!ext_block_ok(fs, pb, 1)) return ext_damaged(fs, "block pointer");
    uint32_t* table = kmalloc(fs->bs);
    if (!table) return -ENOMEM;
    int rc = block_read(fs->dev, (uint64_t)pb * fs->bs, table, fs->bs);
    if (rc == 0) rc = free_collected(f);
    /* The table goes first. If a damaged tree has a loop, the second visit finds the bit clear and stops. */
    if (rc == 0) rc = ext_free_blocks(fs, pb, 1);
    if (rc == 0) f->freed++;
    for (uint32_t i = 0; i < fs->ptrs && rc == 0; i++) rc = free_tree(f, table[i], level - 1);
    kfree(table);
    return rc;
}

/*
 * Drop all blocks from first on. First every pointer to them is removed, then they are
 * freed, see the crash order in ext.h. Writes the inode.
 */
static int cut(ext_inode_t* ei, uint32_t first) {
    ext_fs_t* fs = ei->fs;
    uint32_t top[15];
    uint32_t* tails = 0;              /* pointers removed from tables that stay, up to 3 blocks */
    struct { uint32_t n; int level; } part[3];
    int parts = 0, rc = 0;
    memset(top, 0, sizeof(top));
    if (fs->win_ino == ei->ino) ext_release_window(fs);
    ei->goal = 0;

    if (first > 12) {
        uint64_t rel, span;
        int level = find_tree(fs, first, &rel, &span);
        uint32_t table = level > 0 && rel > 0 ? ei->raw.block[11 + level] : 0;
        if (table) {
            tails = kmalloc(3 * fs->bs);
            if (!tails) return -ENOMEM;
        }
        for (; table; level--) {
            if (!ext_block_ok(fs, table, 1)) rc = ext_damaged(fs, "block pointer");
            else rc = check_target(fs, table, 1);
            if (rc != 0) goto out;
            span /= fs->ptrs;
            uint32_t idx = (uint32_t)(rel / span);
            rel %= span;
            uint32_t from = rel ? idx + 1 : idx, n = fs->ptrs - from;
            uint64_t base = (uint64_t)table * fs->bs;
            uint32_t next = 0;
            if (rel) rc = block_read(fs->dev, base + idx * 4, &next, 4);
            if (rc == 0 && n) rc = block_read(fs->dev, base + from * 4, tails + (uint32_t)parts * fs->ptrs, n * 4);
            if (rc == 0 && n) {
                memset(fs->buf, 0, fs->bs);
                rc = block_write(fs->dev, base + from * 4, fs->buf, n * 4);
            }
            if (rc != 0) goto out;
            part[parts].n = n;
            part[parts++].level = level - 1;
            table = next;
        }
    }
    uint64_t base = 12, span = fs->ptrs;
    for (uint32_t i = 0; i < 15; i++) {
        if (i < 12 ? i >= first : first <= base) {
            top[i] = ei->raw.block[i];
            ei->raw.block[i] = 0;
        }
        if (i >= 12) {
            base += span;
            span *= fs->ptrs;
        }
    }
out:;
    int wrc = ext_iwrite(ei);
    if (wrc == 0) wrc = ext_barrier(fs);
    if (rc == 0) rc = wrc;
    /* If the pointers may still be on the disk, the blocks must stay in use */
    if (rc == 0) {
        freeing_t f = { .fs = fs };
        for (uint32_t i = 0; i < 15 && rc == 0; i++) rc = free_tree(&f, top[i], i < 12 ? 0 : (int)i - 11);
        for (int k = 0; k < parts && rc == 0; k++)
            for (uint32_t i = 0; i < part[k].n && rc == 0; i++)
                rc = free_tree(&f, tails[(uint32_t)k * fs->ptrs + i], part[k].level);
        if (rc == 0) rc = free_collected(&f);
        uint32_t sectors = f.freed * (fs->bs / 512);
        ei->raw.blocks = ei->raw.blocks > sectors ? ei->raw.blocks - sectors : 0;
        if (sectors) {
            wrc = ext_iwrite(ei);
            if (rc == 0) rc = wrc;
        }
    }
    kfree(tails);
    return rc;
}

int ext_resize(ext_inode_t* ei, uint32_t size) {
    ext_fs_t* fs = ei->fs;
    if (ei->too_large || size > max_size(fs)) return -EFBIG;
    uint32_t old = ei->size;
    if (size == old) return 0;
    if (size > old) {
        int rc = zero_tail(ei, old);
        if (rc != 0) return rc;
        ext_set_size(ei, size);
        ext_touch(ei, 1);
        return ext_iwrite(ei);
    }
    ext_set_size(ei, size);
    ext_touch(ei, 1);
    int rc = cut(ei, size / fs->bs + (size % fs->bs != 0));
    int zrc = zero_tail(ei, size);
    return rc != 0 ? rc : zrc;
}

/* Extended attributes in a block of their own, which several inodes can share */
static int drop_xattr_block(ext_fs_t* fs, uint32_t pb) {
    uint32_t head[2]; /* magic, reference count */
    if (!ext_block_ok(fs, pb, 1)) return ext_damaged(fs, "attribute block");
    int rc = block_read(fs->dev, (uint64_t)pb * fs->bs, head, sizeof(head));
    if (rc != 0) return rc;
    if (head[0] != 0xEA020000) return ext_damaged(fs, "attribute block");
    if (head[1] <= 1) return ext_free_blocks(fs, pb, 1);
    head[1]--;
    return block_write(fs->dev, (uint64_t)pb * fs->bs, head, sizeof(head));
}

static int delete_inode(ext_inode_t* ei) {
    ext_fs_t* fs = ei->fs;
    int blocks = has_blocks(ei);
    uint32_t xattr = ei->raw.file_acl;
    ei->raw.file_acl = 0;
    ei->raw.dtime = ext_now();
    int rc;
    if (blocks) {
        ext_set_size(ei, 0);
        rc = cut(ei, 0);
    } else {
        rc = ext_iwrite(ei);
        if (rc == 0) rc = ext_barrier(fs);
    }
    if (rc != 0) return rc;
    if (xattr) {
        rc = drop_xattr_block(fs, xattr);
        if (rc != 0) return rc;
        ei->raw.blocks = 0;
        rc = ext_iwrite(ei);
        if (rc != 0) return rc;
    }
    return ext_free_inode(fs, ei->ino, S_ISDIR(ei->raw.mode));
}

/* Let go of an inode. Without links and users it is deleted. */
void ext_iput(ext_inode_t* ei) {
    ext_fs_t* fs = ei->fs;
    if (ei->refs == 1 && !fs->ro) {
        if (fs->win_ino == ei->ino) ext_release_window(fs);
        if (ei->raw.links == 0 && !fs->ro && delete_inode(ei) != 0)
            kprintf("[ext] %s: inode %u was not deleted completely, e2fsck will finish it\n", fs->dev->name, ei->ino);
    }
    if (--ei->refs > 0) return;
    for (ext_inode_t** at = &fs->inodes; *at; at = &(*at)->next)
        if (*at == ei) {
            *at = ei->next;
            break;
        }
    kfree(ei);
}
