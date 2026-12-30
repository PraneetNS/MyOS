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
    uint32_t* want;             /* what the count of each block should be */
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
        BAD(c, "%s points to block %llu, which cannot be", what, (ull)block);
        return 0;
    }
    return ++c->want[block] == 1;
}

/* Each part of the reference table */
static int walk_refs(check_t* c, const mf_ptr_t* p, int level, uint64_t index) {
    mf_buf_t* b;
    if (mf_ptr_block(p) == 0) return 0;
    if (!hold(c, mf_ptr_block(p), "the reference table")) BAD(c, "a part of the reference table is used twice");
    int rc = mf_read_refs(c->fs, p, level, index, &b);
    if (rc != 0) {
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
    mf_free(links);
    for (uint64_t k = 0; k < c->n_orphans; k++) {
        const found_t* n = find_ino(c, c->orphans[k]);
        if (!n || (n->links && !(n->flags & MF_INO_CUT))) BAD(c, "inode %llu is on the list of deleted files and is none", (ull)c->orphans[k]);
    }
    if (c->n_orphans != gone + cut) BAD(c, "%llu inodes are deleted and %llu on the list", (ull)(gone + cut), (ull)c->n_orphans);
    if (!find_ino(c, MF_ROOT_INO)) BAD(c, "the top folder is missing");
    if (c->used != c->sub->item.used) BAD(c, "%llu blocks in use and not %llu", (ull)c->used, (ull)c->sub->item.used);
    if (c->fresh != c->sub->item.fresh) BAD(c, "%llu new blocks and not %llu", (ull)c->fresh, (ull)c->sub->item.fresh);
    if (c->bad != start) mf_log("fsck: the above is in subvolume %llu\n", (ull)id);
    return 0;
}

int mf_check(mf_fs_t* fs, int with_data) {
    check_t c;
    memset(&c, 0, sizeof(c));
    c.fs = fs;
    c.data = with_data;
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
        if (rc < 0) { BAD(&c, "the list of subvolumes cannot be read"); rc = rc == -EIO ? 0 : rc; break; }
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
        if (rc != 0) { BAD(&c, "the count of block %llu cannot be read", (ull)b); rc = 0; b |= 1023; continue; }
        if (have != c.want[b]) BAD(&c, "block %llu has %u users, the table says %u", (ull)b, c.want[b], have);
        free += have == 0;
    }
    if (rc == 0 && free != fs->old[0].free) BAD(&c, "%llu blocks are free and not %llu", (ull)free, (ull)fs->old[0].free);
    mf_free(c.want);
    mf_free(c.inos);
    mf_free(c.refs);
    mf_free(c.orphans);
    return rc != 0 ? rc : c.bad;
}
