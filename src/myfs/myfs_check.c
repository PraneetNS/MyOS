/*
 * MyFS: is what is on the disk consistent? Reads the last committed state. Used by fsck and
 * after every simulated power cut. It needs memory for one count per block and for all names.
 */

#include "myfs_core.h"
#include "myfs_os.h"

typedef struct { uint64_t ino, parent, size, blocks; uint32_t mode, links, flags; uint64_t seen_blocks, last_block; uint32_t inline_len, target, names; } found_t;
typedef struct { uint64_t ino, dir; uint8_t type; } entry_t;

typedef struct {
    mf_fs_t* fs;
    int data, bad;
    int table;                  /* problems of the reference table */
    int lost;                   /* tree nodes that are gone: what was below them is not known */
    int fix, fixed;
    uint32_t* want;             /* what the count of each block should be */
    uint64_t *old_table, n_old_table, cap_old_table; /* blocks of the reference table itself */
    /* of the subvolume that is being looked at */
    mf_sub_t* sub;
    uint64_t used, fresh;
    int any;
    mf_key_t last;
    found_t* inos;
    entry_t* refs;
    uint64_t *orphans, n_inos, cap_inos, n_refs, cap_refs, n_orphans, cap_orphans;
} check_t;

#define BAD(c, ...) do { (c)->bad++; mf_log("fsck: " __VA_ARGS__); mf_log("\n"); } while (0)
typedef unsigned long long ull;

static int grow(void** p, uint64_t n, uint64_t* cap, size_t size) {
    if (n < *cap) return 0;
    const uint64_t want = *cap ? *cap * 2 : 256;
    void* q = mf_malloc(want * size);
    if (!q) return -ENOMEM;
    if (*p) memcpy(q, *p, *cap * size);
    mf_free(*p);
    *p = q;
    *cap = want;
    return 0;
}

static int hold(check_t* c, uint64_t block, const char* what) {
    if (block < MF_FIRST_DATA || block >= c->fs->super.blocks - MF_SLOTS) {
        c->lost++;
        BAD(c, "%s points to block %llu, which cannot be", what, (ull)block);
        return 0;
    }
    return ++c->want[block] == 1;
}

/* Each part of the reference table */
static int walk_refs(check_t* c, const mf_ptr_t* p, int level, uint64_t index) {
    mf_buf_t* b;
    if (mf_ptr_block(p) == 0) return 0;
    const int lost = c->lost;
    if (!hold(c, mf_ptr_block(p), "the reference table")) {
        BAD(c, "a part of the reference table is used twice");
        c->table++;
        c->lost = lost; /* the table can be made again */
        return 0;
    }
    int rc = grow((void**)&c->old_table, c->n_old_table, &c->cap_old_table, sizeof(*c->old_table));
    if (rc != 0) return rc;
    c->old_table[c->n_old_table++] = mf_ptr_block(p);
    rc = mf_read_refs(c->fs, p, level, index, &b);
    if (rc != 0) {
        c->table++;
        BAD(c, "a part of the reference table cannot be read");
        return rc == -EIO ? 0 : rc;
    }
    for (uint32_t i = 0; level > 0 && i < MF_RIDX && rc == 0; i++)
        rc = walk_refs(c, (const mf_ptr_t*)(b->data + sizeof(mf_refs_t)) + i, level - 1, index * MF_RIDX + i);
    mf_buf_put(c->fs, b);
    return rc;
}

static found_t* last_ino(check_t* c, uint64_t ino) {
    return c->n_inos && c->inos[c->n_inos - 1].ino == ino ? &c->inos[c->n_inos - 1] : 0;
}

static int check_extent(check_t* c, found_t* n, uint64_t off, const uint8_t* d, uint32_t len) {
    mf_extent_t e;
    if (len >= sizeof(e)) memcpy(&e, d, sizeof(e));
    if (len < sizeof(e) || e.count == 0 || e.count > MF_EXTENT_MAX || len != sizeof(e) + e.count * 4 ||
        e.block < MF_FIRST_DATA || e.block + e.count > c->fs->super.blocks - MF_SLOTS || e.gen > c->fs->old[0].gen) {
        BAD(c, "an extent of inode %llu is damaged", (ull)n->ino);
        return 0;
    }
    if (n->seen_blocks && off < n->last_block) BAD(c, "extents of inode %llu overlap", (ull)n->ino);
    n->seen_blocks += e.count;
    n->last_block = off + e.count;
    c->used += e.count;
    if (e.gen >= c->sub->item.made) c->fresh += e.count;
    return 0;
}

static int look_at(check_t* c, const mf_key_t* key, const uint8_t* d, uint32_t len) {
    const uint64_t off = mf_key_off(key);
    const int type = mf_key_type(key);
    int rc;
    if (key->obj == MF_OBJ_ORPHANS && type == MF_T_ORPHAN) {
        rc = grow((void**)&c->orphans, c->n_orphans, &c->cap_orphans, sizeof(*c->orphans));
        if (rc == 0) c->orphans[c->n_orphans++] = off;
        return rc;
    }
    if (type == MF_T_INODE) {
        mf_inode_t i;
        if (len != sizeof(i) || off) { BAD(c, "inode %llu is damaged", (ull)key->obj); return 0; }
        memcpy(&i, d, sizeof(i));
        rc = grow((void**)&c->inos, c->n_inos, &c->cap_inos, sizeof(*c->inos));
        if (rc != 0) return rc;
        found_t* n = &c->inos[c->n_inos++];
        memset(n, 0, sizeof(*n));
        n->ino = key->obj;
        n->parent = i.parent;
        n->size = i.size;
        n->blocks = i.blocks;
        n->mode = i.mode;
        n->links = i.links;
        n->flags = i.flags;
        if (key->obj >= c->sub->item.next_ino) BAD(c, "inode %llu is above the next free number", (ull)key->obj);
        return 0;
    }
    found_t* n = last_ino(c, key->obj); /* the inode has the lowest type */
    if (!n) { BAD(c, "an item of type %d for inode %llu, which does not exist", type, (ull)key->obj); return 0; }
    if (type == MF_T_NAME) {
        uint32_t at = 0;
        uint64_t slots = 0;
        while (at < len) {
            mf_name_t e;
            if (at + sizeof(e) > len) break;
            memcpy(&e, d + at, sizeof(e));
            if (e.len == 0 || at + sizeof(e) + e.len > len || e.slot >= MF_NAME_SLOTS || (slots & (1ULL << e.slot))) break;
            slots |= 1ULL << e.slot;
            if (mf_hash_name(c->fs, (const char*)d + at + sizeof(e), e.len) != off) break;
            rc = grow((void**)&c->refs, c->n_refs, &c->cap_refs, sizeof(*c->refs));
            if (rc != 0) return rc;
            c->refs[c->n_refs++] = (entry_t){ e.ino, key->obj, e.type };
            n->names++;
            at += (uint32_t)sizeof(e) + e.len;
        }
        if (at != len) BAD(c, "a name in folder %llu is damaged", (ull)key->obj);
    } else if (type == MF_T_EXTENT) {
        return check_extent(c, n, off, d, len);
    } else if (type == MF_T_INLINE) {
        n->inline_len = len;
        if (!(n->flags & MF_INO_INLINE)) BAD(c, "inode %llu has small contents without the flag", (ull)n->ino);
    } else if (type == MF_T_TARGET) {
        n->target = len;
    } else if (type != MF_T_XATTR) {
        BAD(c, "an item of the unknown type %d", type);
    }
    return 0;
}

/* The blocks of a tree, for the counts. What two trees share is entered once. */
static int walk_blocks(check_t* c, const mf_ptr_t* p, int level, int is_root_tree) {
    mf_buf_t* b;
    if (!hold(c, mf_ptr_block(p), "a node")) return 0;
    int rc = mf_read_node(c->fs, p, level, &b);
    if (rc != 0) {
        BAD(c, "node %llu cannot be read", (ull)mf_ptr_block(p));
        c->lost++;
        return rc == -EIO ? 0 : rc;
    }
    uint8_t* buf = 0;
    for (int i = 0; i < b->node->count && rc == 0; i++) {
        if (level > 0) {
            rc = walk_blocks(c, &mf_children(b)[i].ptr, level - 1, is_root_tree);
            continue;
        }
        mf_key_t key = mf_items(b)[i].key;
        const uint8_t* d = b->data + mf_items(b)[i].at;
        mf_extent_t e;
        if (is_root_tree || mf_key_type(&key) != MF_T_EXTENT || mf_items(b)[i].len < sizeof(e)) continue;
        memcpy(&e, d, sizeof(e));
        if (mf_items(b)[i].len != sizeof(e) + (size_t)e.count * 4) continue; /* reported elsewhere */
        for (uint32_t k = 0; k < e.count; k++) {
            if (!hold(c, e.block + k, "a file") || !c->data) continue;
            uint32_t crc;
            memcpy(&crc, d + sizeof(e) + k * 4, 4);
            if (!buf && !(buf = mf_malloc(MF_BLOCK))) { rc = -ENOMEM; break; }
            if (c->fs->dev.read(c->fs->dev.ctx, e.block + k, 1, buf) != 0 || mf_crc(buf, MF_BLOCK) != crc)
                BAD(c, "block %llu, in the contents of inode %llu, is damaged", (ull)(e.block + k), (ull)key.obj);
        }
    }
    mf_free(buf);
    mf_buf_put(c->fs, b);
    return rc;
}

/* All items of one subvolume in their order */
static int walk_items(check_t* c, const mf_ptr_t* p, int level, const mf_key_t* low, const mf_key_t* high) {
    mf_buf_t* b;
    c->used++;
    if (mf_ptr_gen(p) >= c->sub->item.made) c->fresh++;
    int rc = mf_read_node(c->fs, p, level, &b);
    if (rc != 0) return rc == -EIO ? 0 : rc; /* reported by walk_blocks */
    for (int i = 0; i < b->node->count && rc == 0; i++) {
        mf_key_t key = level ? mf_children(b)[i].key : mf_items(b)[i].key;
        if ((low && mf_key_cmp(&key, low) < 0) || (high && mf_key_cmp(&key, high) >= 0)) BAD(c, "a key in node %llu is out of order", (ull)b->block);
        if (level) {
            const mf_key_t* next = i + 1 < b->node->count ? &mf_children(b)[i + 1].key : high;
            rc = walk_items(c, &mf_children(b)[i].ptr, level - 1, &key, next);
        } else {
            rc = look_at(c, &key, b->data + mf_items(b)[i].at, mf_items(b)[i].len);
        }
    }
    mf_buf_put(c->fs, b);
    return rc;
}

static found_t* find_ino(check_t* c, uint64_t ino) { /* they are sorted */
    uint64_t lo = 0, hi = c->n_inos;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (c->inos[mid].ino < ino) lo = mid + 1;
        else hi = mid;
    }
    return lo < c->n_inos && c->inos[lo].ino == ino ? &c->inos[lo] : 0;
}

/* Put the numbers into inode k that were counted. Everything else in it stays. */
static int fix_inode(check_t* c, const found_t* n, uint32_t links) {
    mf_inode_t i;
    int rc = mf_getattr(c->fs, c->sub, n->ino, &i);
    if (rc != 0) return rc;
    i.links = links;
    i.blocks = n->seen_blocks;
    if ((n->mode & 0170000U) == 0040000U) i.size = n->names;
    rc = mf_begin(c->fs, c->sub, 0, 1);
    if (rc != 0) return rc;
    c->fixed++;
    return mf_end(c->fs, mf_replace(c->fs, mf_sub_tree(c->sub), mf_key(n->ino, MF_T_INODE, 0), &i, sizeof(i)));
}

static int fix_orphan(check_t* c, uint64_t ino, int add, int cut) {
    const mf_key_t key = mf_key(MF_OBJ_ORPHANS, MF_T_ORPHAN, ino);
    const uint8_t what = cut ? 1 : 0;
    int rc = mf_begin(c->fs, c->sub, 0, 1);
    if (rc != 0) return rc;
    c->fixed++;
    return mf_end(c->fs, add ? mf_replace(c->fs, mf_sub_tree(c->sub), key, &what, 1) : mf_delete(c->fs, mf_sub_tree(c->sub), key));
}

/* What was counted in this subvolume is right. links: per inode, without what the top folder has of its own */
static int fix_sub(check_t* c, const uint32_t* links) {
    mf_subvol_item_t* item = &c->sub->item;
    const uint32_t flags = item->flags;
    int rc = 0;
    if (item->used != c->used || item->fresh != c->fresh || (c->n_inos && item->next_ino <= c->inos[c->n_inos - 1].ino)) {
        item->used = c->used; /* before the changes below, which count on */
        item->fresh = c->fresh;
        if (c->n_inos && item->next_ino <= c->inos[c->n_inos - 1].ino) item->next_ino = c->inos[c->n_inos - 1].ino + 1;
        c->sub->dirty = 1;
        c->fixed++;
    }
    item->flags &= ~MF_SUB_READONLY; /* snapshots too */
    for (uint64_t k = 0; k < c->n_inos && rc == 0; k++) {
        const found_t* n = &c->inos[k];
        const uint32_t have = links[k] + (n->ino == MF_ROOT_INO ? 2 : 0);
        const int is_dir = (n->mode & 0170000U) == 0040000U;
        if (have == 0 && n->links) continue; /* it lost its name: deleting it is not a repair */
        if (have != n->links || n->seen_blocks != n->blocks || (is_dir && n->names != n->size)) rc = fix_inode(c, n, have);
    }
    /* The list of deleted files: missing ones, then those that do not belong there */
    for (uint64_t k = 0; k < c->n_inos && rc == 0; k++) {
        const found_t* n = &c->inos[k];
        const int cut = (n->flags & MF_INO_CUT) != 0;
        if ((links[k] && !cut) || (n->links && !cut) || n->ino == MF_ROOT_INO) continue;
        int listed = 0;
        for (uint64_t o = 0; o < c->n_orphans; o++) listed |= c->orphans[o] == n->ino;
        if (!listed) rc = fix_orphan(c, n->ino, 1, cut && links[k]);
    }
    for (uint64_t o = 0; o < c->n_orphans && rc == 0; o++) {
        const found_t* n = find_ino(c, c->orphans[o]);
        if (!n || (links[n - c->inos] && !(n->flags & MF_INO_CUT))) rc = fix_orphan(c, c->orphans[o], 0, 0);
    }
    if (item->flags != flags) c->sub->dirty = 1;
    item->flags = flags;
    return rc;
}

static int check_sub(check_t* c, uint64_t id) {
    const int start = c->bad;
    c->used = c->fresh = c->n_inos = c->n_refs = c->n_orphans = 0;
    int rc = mf_sub_get(c->fs, id, &c->sub);
    if (rc == 0) rc = walk_items(c, &c->sub->item.root, c->sub->item.level, 0, 0);
    if (rc != 0) return rc;
    uint32_t* links = mf_malloc((c->n_inos + 1) * sizeof(*links));
    if (!links) return -ENOMEM;
    memset(links, 0, (c->n_inos + 1) * sizeof(*links));
    for (uint64_t k = 0; k < c->n_refs; k++) {
        const entry_t* r = &c->refs[k];
        found_t *n = find_ino(c, r->ino), *d = find_ino(c, r->dir);
        if (!n) { BAD(c, "a name in folder %llu stands for inode %llu, which does not exist", (ull)r->dir, (ull)r->ino); continue; }
        const uint32_t kind = n->mode & 0170000U;
        if (r->type != (kind == 0040000U ? MF_DT_DIR : kind == 0120000U ? MF_DT_LINK : MF_DT_FILE)) BAD(c, "a name of inode %llu has the wrong type", (ull)r->ino);
        links[n - c->inos]++;
        if (kind == 0040000U) {
            if (n->parent != r->dir) BAD(c, "folder %llu is not where it says", (ull)r->ino);
            links[n - c->inos]++;           /* its "." */
            if (d) links[d - c->inos]++;    /* its ".." */
        }
    }
    uint64_t gone = 0, cut = 0;
    for (uint64_t k = 0; k < c->n_inos; k++) {
        const found_t* n = &c->inos[k];
        const uint32_t kind = n->mode & 0170000U;
        const uint32_t have = links[k] + (n->ino == MF_ROOT_INO ? 2 : 0);
        if (have != n->links) BAD(c, "inode %llu has %u links and not %u", (ull)n->ino, have, n->links);
        if (n->links == 0) gone++;
        if (n->flags & MF_INO_CUT) cut += n->links != 0;
        if (kind == 0040000U && n->names != n->size) BAD(c, "folder %llu has %u names and not %llu", (ull)n->ino, n->names, (ull)n->size);
        if (kind != 0040000U && n->names) BAD(c, "inode %llu has names and is no folder", (ull)n->ino);
        if (kind == 0120000U && n->target != n->size) BAD(c, "link %llu has the wrong length", (ull)n->ino);
        if (n->seen_blocks != n->blocks) BAD(c, "inode %llu has %llu blocks and not %llu", (ull)n->ino, (ull)n->seen_blocks, (ull)n->blocks);
        if ((n->flags & MF_INO_INLINE) && (n->inline_len != n->size || n->seen_blocks)) BAD(c, "small file %llu is damaged", (ull)n->ino);
        if (n->seen_blocks && !(n->flags & MF_INO_CUT) && n->last_block > (n->size + MF_BLOCK - 1) / MF_BLOCK)
            BAD(c, "inode %llu has blocks behind its end", (ull)n->ino);
    }
    for (uint64_t k = 0; k < c->n_orphans; k++) {
        const found_t* n = find_ino(c, c->orphans[k]);
        if (!n || (n->links && !(n->flags & MF_INO_CUT))) BAD(c, "inode %llu is on the list of deleted files and is none", (ull)c->orphans[k]);
    }
    if (c->n_orphans != gone + cut) BAD(c, "%llu inodes are deleted and %llu on the list", (ull)(gone + cut), (ull)c->n_orphans);
    if (!find_ino(c, MF_ROOT_INO)) BAD(c, "the top folder is missing");
    if (c->used != c->sub->item.used) BAD(c, "%llu blocks in use and not %llu", (ull)c->used, (ull)c->sub->item.used);
    if (c->fresh != c->sub->item.fresh) BAD(c, "%llu new blocks and not %llu", (ull)c->fresh, (ull)c->sub->item.fresh);
    if (c->bad != start) mf_log("fsck: the above is in subvolume %llu\n", (ull)id);
    if (c->bad != start && c->fix) rc = fix_sub(c, links);
    mf_free(links);
    return rc;
}

/* The caller frees what is in *out */
static int look(mf_fs_t* fs, int with_data, int fix, check_t* out) {
    check_t c;
    memset(&c, 0, sizeof(c));
    c.fs = fs;
    c.data = with_data;
    c.fix = fix;
    const uint64_t blocks = fs->super.blocks;
    c.want = mf_malloc(blocks * sizeof(*c.want));
    if (!c.want) return -ENOMEM;
    memset(c.want, 0, blocks * sizeof(*c.want));
    for (uint32_t i = 0; i < MF_FIRST_DATA; i++) c.want[i] = 1;
    for (uint32_t i = 1; i <= MF_SLOTS; i++) c.want[blocks - i] = 1;

    int rc = walk_refs(&c, &fs->old[0].refs, fs->old[0].refs_level, 0);
    if (rc == 0) rc = walk_blocks(&c, &fs->old[0].root, fs->old[0].root_level, 1);
    /* All subvolumes, those that are being deleted too: their blocks are still counted */
    uint64_t id = 0;
    mf_tree_t rt = { &fs->super.root, &fs->super.root_level, 0 };
    while (rc == 0) {
        mf_path_t p;
        mf_subvol_item_t item;
        rc = mf_seek(fs, rt, mf_key(id + 1, MF_T_SUBVOL, 0), &p);
        if (rc == 0) break;
        if (rc < 0) { BAD(&c, "the list of subvolumes cannot be read"); c.lost++; rc = rc == -EIO ? 0 : rc; break; }
        id = mf_item(&p)->key.obj;
        const int ok = mf_item(&p)->len == sizeof(item);
        if (ok) memcpy(&item, mf_item_data(&p), sizeof(item));
        mf_release(fs, &p);
        rc = 0;
        if (!ok) { BAD(&c, "subvolume %llu is damaged", (ull)id); continue; }
        rc = walk_blocks(&c, &item.root, item.level, 0);
        if (rc == 0 && !(item.flags & MF_SUB_DYING)) rc = check_sub(&c, id);
    }
    uint64_t free = 0;
    for (uint64_t b = 0; b < blocks && rc == 0; b++) {
        uint32_t have;
        rc = mf_ref_count(fs, b, &have);
        if (rc != 0) { BAD(&c, "the count of block %llu cannot be read", (ull)b); c.table++; rc = 0; b |= 1023; continue; }
        if (have != c.want[b]) {
            c.table++;
            BAD(&c, "block %llu has %u users, the table says %u", (ull)b, c.want[b], have);
        }
        free += have == 0;
    }
    if (rc == 0 && free != fs->old[0].free) {
        c.table++;
        BAD(&c, "%llu blocks are free and not %llu", (ull)free, (ull)fs->old[0].free);
    }
    mf_free(c.inos);
    mf_free(c.refs);
    mf_free(c.orphans);
    *out = c;
    return rc != 0 ? rc : c.bad;
}

static void forget(check_t* c) {
    mf_free(c->want);
    mf_free(c->old_table);
}

int mf_check(mf_fs_t* fs, int with_data) {
    check_t c;
    memset(&c, 0, sizeof(c));
    int rc = look(fs, with_data, 0, &c);
    forget(&c);
    return rc;
}

/*
 * A whole new reference table from what the trees say. The first commit still counts the blocks of the
 * old table as used, so a power cut leaves either the old state, untouched, or the new one. The second frees them.
 */
static int new_table(mf_fs_t* fs, const check_t* c) {
    const mf_ptr_t none = { 0, 0, 0 };
    const uint64_t blocks = fs->super.blocks;
    fs->old[0].refs = none;
    fs->old[1].gen = 0;
    fs->pinned_now = fs->pinned_old = 0;
    fs->super.free = 0;
    int rc = 0;
    for (uint64_t part = 0; part * MF_COUNTS < blocks && rc == 0; part++) {
        const uint64_t first = part * MF_COUNTS, n = blocks - first < MF_COUNTS ? blocks - first : MF_COUNTS;
        uint32_t used = 0;
        for (uint64_t k = 0; k < n; k++) used += c->want[first + k] != 0;
        fs->super.free += n - used;
        if (!used) continue;
        mf_buf_t* b;
        rc = mf_refs_change(fs, 0, part, &b);
        if (rc == 0) memcpy(b->data + sizeof(mf_refs_t), c->want + first, n * sizeof(uint32_t));
    }
    if (rc == 0) rc = mf_commit(fs);
    if (rc != 0) return rc;
    rc = mf_begin(fs, 0, 0, 1);
    for (uint64_t k = 0; k < c->n_old_table && rc >= 0; k++) rc = mf_ref_drop(fs, c->old_table[k]);
    rc = mf_end(fs, rc < 0 ? rc : 0);
    return rc != 0 ? rc : mf_commit(fs);
}

int mf_repair(mf_fs_t* fs) {
    check_t c;
    memset(&c, 0, sizeof(c));
    int fixed = 0, rc = look(fs, 0, 0, &c);
    const int bad = rc;
    if (rc > 0 && c.lost) {
        mf_log("fsck: a part of a tree is lost, so this cannot be repaired. Copy the files that can still be read\n");
        rc = -EIO;
    }
    if (rc > 0) {
        /* Mounted for reading, so that a damaged table does not stop the mount */
        fs->read_only = 0;
        rc = c.table ? new_table(fs, &c) : mf_count_pinned(fs, &fs->pinned_old);
        fixed = c.table;
    }
    forget(&c);
    if (rc != 0 || bad == 0) return rc;
    memset(&c, 0, sizeof(c));
    rc = look(fs, 0, 1, &c);
    fixed += c.fixed;
    forget(&c);
    if (rc >= 0) rc = mf_commit(fs);
    if (rc == 0) rc = fs->dev.flush(fs->dev.ctx);
    return rc != 0 ? rc : fixed;
}
