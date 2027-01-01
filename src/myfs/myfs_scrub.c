/*
 * MyFS while it is in use: read every used block of the last committed state and compare it with its checksum, and
 * tell the disk which blocks nobody needs. Both go in steps, so that the caller can give up its lock in between.
 *
 * The scrub reads past the cache of nodes, because that would hide what is wrong on the disk. What a commit replaces
 * meanwhile is skipped or read in its new version. A block that several snapshots share is read once for each.
 */

#include "myfs_core.h"
#include "myfs_os.h"

typedef unsigned long long ull;
typedef struct { mf_fs_t* fs; mf_scrub_t* s; int64_t left; const char* what; } walk_t;

static void bad(walk_t* w, uint64_t block, uint64_t ino) {
    w->s->bad++;
    w->fs->bad_blocks++;
    if (ino) mf_log("myfs: scrub: block %llu, in the contents of inode %llu, is damaged\n", (ull)block, (ull)ino);
    else mf_log("myfs: scrub: block %llu, in %s, is damaged\n", (ull)block, w->what);
}

static int in_range(const mf_fs_t* fs, uint64_t block, uint32_t count) {
    return block >= MF_FIRST_DATA && block + count <= fs->super.blocks - MF_SLOTS;
}

/* 1: the block is as the pointer says */
static int read_checked(walk_t* w, const mf_ptr_t* p, uint8_t* buf) {
    const uint64_t block = mf_ptr_block(p);
    w->s->blocks++;
    w->left--;
    if (in_range(w->fs, block, 1) && w->fs->dev.read(w->fs->dev.ctx, block, 1, buf) == 0 && mf_crc(buf, MF_BLOCK) == p->crc) return 1;
    bad(w, block, 0);
    return 0;
}

static int scrub_refs(walk_t* w, const mf_ptr_t* p, int level, uint64_t first) {
    uint64_t span = 1; /* leaves below each pointer */
    for (int i = 1; i < level; i++) span *= MF_RIDX;
    if (mf_ptr_block(p) == 0) return 0;
    uint8_t* buf = mf_malloc(MF_BLOCK);
    if (!buf) return -ENOMEM;
    int rc = 0;
    if (read_checked(w, p, buf) && level > 0) {
        const mf_ptr_t* ptr = (const mf_ptr_t*)(buf + sizeof(mf_refs_t));
        for (uint32_t i = 0; i < MF_RIDX && rc == 0; i++) {
            const uint64_t from = first + i * span;
            if (from + span <= w->s->index) continue;
            rc = scrub_refs(w, &ptr[i], level - 1, from);
            if (rc == 0) w->s->index = from + span; /* also past a damaged one */
            if (rc == 0 && w->left <= 0) rc = 1;
        }
    }
    mf_free(buf);
    return rc;
}

static int scrub_extent(walk_t* w, uint64_t ino, const uint8_t* d, uint32_t len) {
    mf_extent_t e;
    memcpy(&e, d, len < sizeof(e) ? len : sizeof(e));
    if (len < sizeof(e) || e.count > MF_EXTENT_MAX || len != sizeof(e) + e.count * 4 || !in_range(w->fs, e.block, e.count)) {
        bad(w, 0, ino);
        return 0;
    }
    uint32_t room = e.count;
    uint8_t* buf = 0;
    while (room && !(buf = mf_malloc((size_t)room * MF_BLOCK))) room /= 2;
    if (!buf) return -ENOMEM;
    for (uint32_t k = 0; k < e.count;) {
        uint32_t n = e.count - k < room ? e.count - k : room;
        if (w->fs->dev.read(w->fs->dev.ctx, e.block + k, n, buf) != 0) { /* which one is it? */
            if (n > 1) { room = 1; continue; }
            bad(w, e.block + k, ino);
        } else {
            for (uint32_t i = 0; i < n; i++) {
                uint32_t crc;
                memcpy(&crc, d + sizeof(e) + (k + i) * 4, 4);
                if (mf_crc(buf + (size_t)i * MF_BLOCK, MF_BLOCK) != crc) bad(w, e.block + k + i, ino);
            }
        }
        k += n;
    }
    mf_free(buf);
    w->s->blocks += e.count;
    w->left -= e.count;
    return 0;
}

static mf_key_t after(mf_key_t k) {
    if (++k.off == 0) k.obj++;
    return k;
}

/* A tree from s->key on. The root tree is only checked itself; *sub gets the first subvolume from s->key on. 1: go on later */
static int scrub_tree(walk_t* w, const mf_ptr_t* p, int level, mf_subvol_item_t* sub) {
    uint8_t* data = mf_malloc(MF_BLOCK);
    if (!data) return -ENOMEM;
    mf_buf_t b;
    memset(&b, 0, sizeof(b));
    b.data = data;
    int rc = 0;
    if (!read_checked(w, p, data)) goto out;
    if (!mf_node_ok(w->fs, &b, p, level)) {
        bad(w, mf_ptr_block(p), 0);
        goto out;
    }
    for (int i = 0; i < b.node->count && rc == 0; i++) {
        const int more = i + 1 < b.node->count;
        if (level > 0) {
            const mf_child_t* c = mf_children(&b);
            if (more && mf_key_cmp(&c[i + 1].key, &w->s->key) <= 0) continue;
            rc = scrub_tree(w, &c[i].ptr, level - 1, sub);
            if (rc == 0 && more && mf_key_cmp(&c[i + 1].key, &w->s->key) > 0) w->s->key = c[i + 1].key;
        } else {
            const mf_item_t it = mf_items(&b)[i];
            mf_key_t key = it.key;
            if (mf_key_cmp(&key, &w->s->key) < 0) continue;
            if (sub) {
                if (mf_key_type(&key) != MF_T_SUBVOL || it.len != sizeof(*sub)) continue;
                memcpy(sub, data + it.at, sizeof(*sub));
                w->s->key = key;
                rc = 2;
                break;
            }
            if (mf_key_type(&key) == MF_T_EXTENT) rc = scrub_extent(w, key.obj, data + it.at, it.len);
            w->s->key = after(key);
        }
        /* After the last one, the node above moves the cursor on first: the node may be a damaged one */
        if (rc == 0 && more && w->left <= 0) rc = 1;
    }
out:
    mf_free(data);
    return rc;
}

int mf_scrub(mf_fs_t* fs, mf_scrub_t* s, uint32_t blocks) {
    const mf_super_t* super = &fs->old[0];
    walk_t w = { fs, s, blocks, "the reference table" };
    int rc = 0;
    if (s->part == 0) {
        rc = scrub_refs(&w, &super->refs, super->refs_level, 0);
        if (rc != 0) return rc;
        s->part = 1;
        s->sub = 0;
        memset(&s->key, 0, sizeof(s->key));
    }
    while (w.left > 0) {
        /* Which subvolume is next? The cursor inside of it is in s->key. */
        mf_subvol_item_t item;
        mf_key_t inside = s->key;
        s->key = mf_key(s->sub, 0, 0);
        w.what = "the tree of subvolumes";
        const int64_t left = w.left;
        w.left = INT64_MAX;
        rc = scrub_tree(&w, &super->root, super->root_level, &item);
        w.left = left - 1;
        if (rc != 2) return rc; /* 0: that was all */
        if (s->key.obj != s->sub) memset(&inside, 0, sizeof(inside)); /* another one */
        s->sub = s->key.obj;
        s->key = inside;
        w.what = "a tree";
        rc = scrub_tree(&w, &item.root, item.level, 0);
        if (rc != 0) return rc;
        s->sub++;
        memset(&s->key, 0, sizeof(s->key));
    }
    return 1;
}

int mf_trim(mf_fs_t* fs, uint64_t* part, uint32_t parts, uint64_t* blocks) {
    const uint64_t all = (fs->super.blocks + MF_COUNTS - 1) / MF_COUNTS;
    if (!fs->dev.discard) return -EOPNOTSUPP;
    if (fs->read_only) return -EROFS;
    if (*part == 0 && !(fs->test_flags & MF_BUG_TRIM)) {
        const int src = mf_settle(fs);
        if (src != 0) return src;
    }
    uint32_t* used = mf_malloc(MF_COUNTS * sizeof(*used));
    if (!used) return -ENOMEM;
    int rc = 0;
    for (; rc == 0 && *part < all && parts > 0; ++*part, parts--) {
        /* Free in the state that is being made, and in both on the disk */
        rc = mf_used_counts(fs, *part, used);
        const uint64_t base = *part * MF_COUNTS;
        const uint32_t end = fs->super.blocks - base < MF_COUNTS ? (uint32_t)(fs->super.blocks - base) : (uint32_t)MF_COUNTS;
        for (uint32_t k = 0, run = 0; k <= end && rc == 0; k++) {
            if (k < end && used[k] == 0) { run++; continue; }
            if (run >= 8) { /* smaller pieces are not worth a request */
                rc = fs->dev.discard(fs->dev.ctx, base + k - run, run);
                *blocks += run;
            }
            run = 0;
        }
    }
    mf_free(used);
    return rc != 0 ? rc : *part < all;
}
