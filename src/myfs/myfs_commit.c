/* MyFS: from one state on the disk to the next, mount, mkfs, and snapshots */

#include "myfs_core.h"
#include "myfs_os.h"

#define OP_BLOCKS 48 /* nodes that one operation can copy, at most */

static mf_tree_t root_tree(mf_fs_t* fs) {
    mf_tree_t t = { &fs->super.root, &fs->super.root_level, 0 };
    return t;
}

mf_tree_t mf_sub_tree(mf_sub_t* s) {
    mf_tree_t t = { &s->item.root, &s->item.level, s };
    return t;
}

/* ---- commit ---- */

/* Write the changed nodes of a tree from the leaves up, and put the checksums into the pointers */
static int write_tree(mf_fs_t* fs, mf_ptr_t* link, int level) {
    mf_buf_t* b;
    if (mf_ptr_gen(link) != fs->super.gen) return 0;
    int rc = mf_read_node(fs, link, level, &b);
    if (rc != 0) return rc;
    for (int i = 0; level > 0 && i < b->node->count && rc == 0; i++) rc = write_tree(fs, &mf_children(b)[i].ptr, level - 1);
    if (rc == 0) {
        *link = mf_make_ptr(b->block, b->gen, mf_crc(b->data, MF_BLOCK));
        rc = fs->dev.write(fs->dev.ctx, b->block, 1, b->data);
    }
    mf_buf_put(fs, b);
    return rc;
}

static uint32_t super_crc(const uint8_t* block) {
    mf_super_t s;
    memcpy(&s, block, sizeof(s));
    s.crc = 0;
    uint32_t c[2] = { mf_crc(&s, sizeof(s)), mf_crc(block + sizeof(s), MF_BLOCK - sizeof(s)) };
    return mf_crc(c, sizeof(c));
}

/* The table: give each changed part a place. That changes counts, maybe in further parts, which join
 * the end of the list. Each part is on it only once, so this ends. */
static int place_refs(mf_fs_t* fs) {
    for (mf_buf_t* b = fs->dirty_refs.next; b != &fs->dirty_refs; b = b->next) {
        uint32_t got;
        mf_buf_t* was;
        int rc = mf_alloc(fs, 1, &b->block, &got);
        if (rc == 0) rc = mf_refs_buf(fs, &fs->old[0], b->level, b->index, &was);
        if (rc != 0) return rc;
        if (!was) continue;
        rc = mf_ref_drop(fs, was->block);
        mf_buf_put(fs, was);
        if (rc < 0) return rc;
    }
    return 0;
}

static int write_refs(mf_fs_t* fs) {
    for (int level = 0; level <= fs->super.refs_level; level++) {
        for (mf_buf_t* b = fs->dirty_refs.next; b != &fs->dirty_refs; b = b->next) {
            if (b->level != level) continue;
            b->gen = fs->super.gen;
            mf_ptr_t p = mf_make_ptr(b->block, b->gen, mf_crc(b->data, MF_BLOCK));
            int rc = fs->dev.write(fs->dev.ctx, b->block, 1, b->data);
            if (rc != 0) return rc;
            if (level == fs->super.refs_level) {
                fs->super.refs = p;
                continue;
            }
            mf_buf_t* above;
            rc = mf_refs_change(fs, level + 1, b->index / MF_RIDX, &above); /* it exists already */
            if (rc != 0) return rc;
            ((mf_ptr_t*)(above->data + sizeof(mf_refs_t)))[b->index % MF_RIDX] = p;
        }
    }
    return 0;
}

static int write_state(mf_fs_t* fs, uint8_t* block) {
    mf_tree_t rt = root_tree(fs);
    int rc = 0;
    for (mf_sub_t* s = fs->subs; s && rc == 0; s = s->next)
        if (s->dirty) rc = mf_replace(fs, rt, mf_key(s->id, MF_T_SUBVOL, 0), &s->item, sizeof(s->item));
    if (rc == 0) rc = place_refs(fs);
    /* From here on no block changes its place */
    for (mf_sub_t* s = fs->subs; s && rc == 0; s = s->next) {
        if (!s->dirty) continue;
        rc = write_tree(fs, &s->item.root, s->item.level);
        mf_path_t p;
        if (rc == 0) rc = mf_search(fs, rt, mf_key(s->id, MF_T_SUBVOL, 0), 0, &p);
        if (rc < 0) break;
        if (rc == 1 && p.n[0]->dirty) memcpy(mf_item_data(&p), &s->item, sizeof(s->item));
        else rc = -EIO;
        mf_release(fs, &p);
        if (rc == 1) rc = 0;
    }
    if (rc == 0) rc = write_tree(fs, &fs->super.root, fs->super.root_level);
    if (rc == 0) rc = write_refs(fs);
    if (rc == 0 && !(fs->test_flags & MF_BUG_NO_FLUSH)) rc = fs->dev.flush(fs->dev.ctx);
    if (rc != 0) return rc;

    fs->super.prev_gen = fs->old[0].gen;
    memset(block, 0, MF_BLOCK);
    fs->super.crc = 0;
    memcpy(block, &fs->super, sizeof(fs->super));
    fs->super.crc = super_crc(block);
    memcpy(block, &fs->super, sizeof(fs->super));
    const uint64_t slot = fs->super.gen % MF_SLOTS;
    rc = fs->dev.write(fs->dev.ctx, MF_FIRST_SUPER + slot, 1, block);
    if (rc == 0) rc = fs->dev.flush(fs->dev.ctx);
    if (rc != 0) return rc;
    /* Done. The copy is against a bad spot on the disk and gets there with the next flush. */
    if (fs->dev.write(fs->dev.ctx, fs->super.blocks - MF_SLOTS + slot, 1, block) != 0)
        mf_log("myfs: the copy of the superblock could not be written\n");
    return 0;
}

static int commit_now(mf_fs_t* fs) {
    uint8_t* block = mf_malloc(MF_BLOCK);
    if (!block) return -ENOMEM;
    if (fs->on_commit) fs->on_commit(fs, fs->super.gen, 0);
    fs->committing = 1;
    int rc = write_state(fs, block);
    fs->committing = 0;
    mf_free(block);
    if (rc != 0) return mf_broken(fs, rc, "a commit failed");

    for (mf_sub_t* s = fs->subs; s; s = s->next) s->dirty = 0;
    while (fs->dirty.next != &fs->dirty) mf_make_clean(fs, fs->dirty.next);
    fs->dirty_count = 0;
    memset(fs->refs_hash, 0, sizeof(fs->refs_hash));
    while (fs->dirty_refs.next != &fs->dirty_refs) {
        mf_buf_t* b = fs->dirty_refs.next;
        mf_buf_forget(fs, b->block);
        b->hash_next = fs->hash[b->block % MF_HASH];
        fs->hash[b->block % MF_HASH] = b;
        mf_make_clean(fs, b);
    }
    fs->dirty_refs_count = 0;
    fs->old[1] = fs->old[0];
    fs->old[0] = fs->super;
    fs->pinned_old = fs->pinned_now;
    fs->pinned_now = 0;
    fs->super.gen++;
    if (fs->on_commit) fs->on_commit(fs, fs->old[0].gen, 1);
    return 0;
}

static int is_dirty(const mf_fs_t* fs) {
    if (fs->dirty_count || fs->dirty_refs_count) return 1;
    for (const mf_sub_t* s = fs->subs; s; s = s->next) if (s->dirty) return 1;
    return 0;
}

static int write_back(mf_fs_t* fs) {
    return fs->write_back ? fs->write_back(fs) : 0;
}

static int commit_all(mf_fs_t* fs) {
#ifndef MYOS_MUTATE_COMMIT_ORDER
    int rc = write_back(fs);
    if (rc != 0) return rc;
#endif
    return commit_now(fs);
}

int mf_commit(mf_fs_t* fs) {
    if (fs->broken) return -EIO;
    if (fs->read_only) return 0;
    int rc = write_back(fs);
    return rc != 0 || !is_dirty(fs) ? rc : commit_now(fs);
}

int mf_settle(mf_fs_t* fs) {
    int rc = mf_commit(fs);
    for (int i = 0; i < 2 && rc == 0 && fs->pinned_now + fs->pinned_old > 0; i++) rc = commit_all(fs);
    return rc;
}

static int over_quota(const mf_fs_t* fs, const mf_sub_t* s, uint64_t need) {
    const mf_subvol_item_t* i = &s->item;
    need += fs->promised;
    return (i->quota_used && i->used + need > i->quota_used) || (i->quota_fresh && i->fresh + need > i->quota_fresh);
}

int mf_begin(mf_fs_t* fs, mf_sub_t* s, uint32_t need, int frees) {
    if (fs->read_only) return -EROFS;
    if (fs->broken) return -EIO;
    if (fs->writing_back) { /* the checks were made when the program wrote */
        fs->changed = 0;
        return mf_available(fs) < (int64_t)need + OP_BLOCKS + fs->reserve / 4 ? -ENOSPC : 0;
    }
    int rc = 0;
    if (s && !frees) {
        if (s->item.flags & (MF_SUB_READONLY | MF_SUB_DYING)) return -EROFS;
        /* What is overwritten counts twice until it is written */
        if (over_quota(fs, s, need) && fs->promised) rc = write_back(fs);
        if (rc == 0 && over_quota(fs, s, need)) rc = -EDQUOT;
        if (rc != 0) return rc;
    } else if (s && (s->item.flags & MF_SUB_READONLY)) {
        return -EROFS;
    }
    if (fs->dirty_count + fs->dirty_refs_count >= fs->dirty_max) rc = commit_all(fs);
    /* Freed blocks come back after two commits */
    const int64_t want = (int64_t)need + OP_BLOCKS + (frees ? fs->reserve / 4 : fs->reserve);
#define SHORT(fs) (mf_available(fs) < want + (int64_t)(frees ? 0 : (fs)->promised))
    for (int i = 0; i < 3 && rc == 0 && SHORT(fs) && fs->pinned_now + fs->pinned_old + fs->promised > 0; i++) rc = commit_all(fs);
    if (rc == 0 && SHORT(fs)) rc = -ENOSPC;
    fs->changed = 0;
    return rc;
}

int mf_end(mf_fs_t* fs, int rc) {
    if (rc < 0 && fs->changed) mf_broken(fs, rc, "a change could not be finished");
    fs->changed = 0;
    return rc;
}

/* ---- mount ---- */

static mf_fs_t* new_fs(const mf_dev_t* dev) {
    mf_fs_t* fs = mf_malloc(sizeof(*fs));
    if (!fs) return 0;
    memset(fs, 0, sizeof(*fs));
    fs->dev = *dev;
    fs->lru.next = fs->lru.prev = &fs->lru;
    fs->dirty.next = fs->dirty.prev = &fs->dirty;
    fs->dirty_refs.next = fs->dirty_refs.prev = &fs->dirty_refs;
    fs->clean_max = 1024;
    fs->dirty_max = 1024;
    return fs;
}

static void set_reserve(mf_fs_t* fs) {
    uint64_t r = fs->super.blocks / 100;
    fs->reserve = r < 256 ? 256 : r > 16384 ? 16384 : (uint32_t)r;
    if (fs->reserve > fs->super.blocks / 16) fs->reserve = (uint32_t)(fs->super.blocks / 16);
}

void mf_unmount(mf_fs_t* fs) {
    mf_drop_all(fs);
    while (fs->subs) {
        mf_sub_t* s = fs->subs;
        fs->subs = s->next;
        mf_free(s);
    }
    mf_free(fs);
}

static int super_ok(const mf_dev_t* dev, const uint8_t* block, mf_super_t* s) {
    memcpy(s, block, sizeof(*s));
    return s->magic == MF_SUPER_MAGIC && s->crc == super_crc(block) && s->blocks >= MF_MIN_BLOCKS && s->blocks <= dev->blocks &&
           s->blocks <= MF_MAX_BLOCKS && s->gen > 0 && s->root_level < MF_LEVELS && s->refs_level > 0 && s->refs_level < MF_LEVELS;
}

int mf_mount(const mf_dev_t* dev, uint32_t flags, mf_fs_t** out) {
    if (dev->blocks < MF_MIN_BLOCKS) return -EINVAL;
    mf_fs_t* fs = new_fs(dev);
    mf_super_t* all = mf_malloc(2 * MF_SLOTS * sizeof(*all));
    uint8_t* block = mf_malloc(MF_BLOCK);
    int n = 0, rc = -ENOMEM;
    if (!fs || !all || !block) goto out;
    int readable = 0;
    uint64_t end = dev->blocks; /* the file system can be smaller than the disk: the first group knows */
    for (uint32_t i = 0; i < 2 * MF_SLOTS; i++) {
        uint64_t at = i < MF_SLOTS ? MF_FIRST_SUPER + i : end - 2 * MF_SLOTS + i;
        if (dev->read(dev->ctx, at, 1, block) != 0) continue;
        readable++;
        if (!super_ok(dev, block, &all[n])) continue;
        if (i < MF_SLOTS) end = all[n].blocks;
        n++;
    }
    rc = readable ? -EINVAL : -EIO;
    const mf_super_t *cur = 0, *prev = 0;
    for (int i = 0; i < n; i++) if (!cur || all[i].gen > cur->gen) cur = &all[i];
    if (!cur) goto out;
    const uint64_t newest = cur->gen;
    for (int turn = 0; turn < ((flags & MF_MOUNT_ROLLBACK) ? 2 : 1); turn++) {
        if (turn) cur = prev;
        prev = 0;
        for (int i = 0; cur && i < n; i++)
            if (cur->prev_gen && all[i].gen == cur->prev_gen && memcmp(all[i].uuid, cur->uuid, 16) == 0) prev = &all[i];
    }
    rc = -ENOENT; /* nothing to go back to */
    if (!cur) goto out;
    rc = -EOPNOTSUPP;
    if (cur->version != MF_VERSION || cur->incompat) goto out;
    fs->read_only = (flags & MF_MOUNT_RO) != 0;
    if (cur->ro_compat && !fs->read_only) {
        mf_log("myfs: written by a newer version, mounted read-only\n");
        fs->read_only = 1;
    }
    fs->super = fs->old[0] = *cur;
    if (prev) fs->old[1] = *prev;
    fs->super.gen = newest + 1;
    fs->hint = MF_FIRST_DATA;
    set_reserve(fs);
    rc = fs->read_only ? 0 : mf_count_pinned(fs, &fs->pinned_old);
out:
    mf_free(all);
    mf_free(block);
    if (rc != 0 && fs) mf_unmount(fs);
    else *out = fs;
    return rc;
}

int mf_mkfs(const mf_dev_t* dev, const mf_mkfs_t* how) {
    if (dev->blocks < MF_MIN_BLOCKS) return -ENOSPC;
    mf_fs_t* fs = new_fs(dev);
    mf_sub_t* s = mf_malloc(sizeof(*s));
    uint8_t* block = mf_malloc(MF_BLOCK);
    int rc = -ENOMEM;
    if (!fs || !s || !block) goto out;
    memset(s, 0, sizeof(*s));
    memset(block, 0, MF_BLOCK);
    mf_super_t* sb = &fs->super;
    sb->magic = MF_SUPER_MAGIC;
    sb->version = MF_VERSION;
    memcpy(sb->uuid, how->uuid, 16);
    memcpy(sb->hash_key, how->hash_key, 16);
    sb->gen = 1;
    sb->blocks = sb->free = dev->blocks > MF_MAX_BLOCKS ? MF_MAX_BLOCKS : dev->blocks;
    sb->next_subvol = 2;
    sb->refs_level = 1;
    for (uint64_t reach = (uint64_t)MF_COUNTS * MF_RIDX; reach < sb->blocks; reach *= MF_RIDX) sb->refs_level++;

    /* No superblock of an older file system may survive, not at the end of the disk either */
    rc = 0;
    for (uint32_t i = 0; i < MF_SLOTS && rc == 0; i++) {
        rc = dev->write(dev->ctx, MF_FIRST_SUPER + i, 1, block);
        if (rc == 0) rc = dev->write(dev->ctx, sb->blocks - MF_SLOTS + i, 1, block);
    }
    if (rc == 0) rc = dev->flush(dev->ctx);
    for (uint64_t b = 0; b < MF_FIRST_DATA + MF_SLOTS && rc == 0; b++) { /* never given out */
        uint64_t at = b < MF_FIRST_DATA ? b : sb->blocks - MF_SLOTS + b - MF_FIRST_DATA;
        mf_buf_t* part;
        rc = mf_refs_change(fs, 0, at / MF_COUNTS, &part);
        if (rc == 0) ((uint32_t*)(part->data + sizeof(mf_refs_t)))[at % MF_COUNTS] = 1;
        if (rc == 0) sb->free--;
    }
    fs->hint = MF_FIRST_DATA;
    if (rc == 0) rc = mf_new_root(fs, root_tree(fs));
    if (rc != 0) goto out;

    s->id = 1;
    s->item.made = 1;
    s->item.next_ino = MF_FIRST_INO;
    s->item.name_len = 4;
    memcpy(s->item.name, "root", 4);
    s->next = fs->subs;
    fs->subs = s;
    mf_sub_t* sub = s;
    s = 0; /* belongs to fs now */
    rc = mf_new_root(fs, mf_sub_tree(sub));
    mf_inode_t top;
    memset(&top, 0, sizeof(top));
    top.mode = 0040755;
    top.links = 2;
    top.parent = MF_ROOT_INO;
    top.atime = top.mtime = top.ctime = top.btime = dev->now(dev->ctx);
    if (rc == 0) rc = mf_insert(fs, mf_sub_tree(sub), mf_key(MF_ROOT_INO, MF_T_INODE, 0), &top, sizeof(top));
    if (rc == 0) rc = commit_now(fs);
    if (rc == 0) rc = dev->flush(dev->ctx);
out:
    mf_free(block);
    mf_free(s);
    if (fs) mf_unmount(fs);
    return rc;
}

/* ---- subvolumes ---- */

static int read_sub(mf_fs_t* fs, uint64_t at_least, uint64_t* id, mf_subvol_item_t* item) {
    mf_path_t p;
    int rc = mf_seek(fs, root_tree(fs), mf_key(at_least, MF_T_SUBVOL, 0), &p);
    if (rc <= 0) return rc ? rc : -ENOENT;
    rc = mf_item(&p)->len == sizeof(*item) ? 0 : -EIO;
    if (rc == 0) {
        *id = mf_item(&p)->key.obj;
        memcpy(item, mf_item_data(&p), sizeof(*item));
        if (item->level >= MF_LEVELS || item->name_len > sizeof(item->name)) rc = -EIO;
    }
    mf_release(fs, &p);
    for (mf_sub_t* s = fs->subs; rc == 0 && s; s = s->next) if (s->id == *id) *item = s->item; /* newer */
    return rc;
}

int mf_sub_get(mf_fs_t* fs, uint64_t id, mf_sub_t** out) {
    for (mf_sub_t* s = fs->subs; s; s = s->next) {
        if (s->id != id) continue;
        *out = s;
        return s->item.flags & MF_SUB_DYING ? -ENOENT : 0;
    }
    mf_sub_t* s = mf_malloc(sizeof(*s));
    if (!s) return -ENOMEM;
    memset(s, 0, sizeof(*s));
    int rc = read_sub(fs, id, &s->id, &s->item);
    if (rc == 0 && s->id != id) rc = -ENOENT;
    if (rc != 0) {
        mf_free(s);
        return rc;
    }
    s->next = fs->subs;
    fs->subs = s;
    *out = s;
    return s->item.flags & MF_SUB_DYING ? -ENOENT : 0;
}

int mf_sub_next(mf_fs_t* fs, uint64_t after, uint64_t* id, mf_subvol_item_t* item) {
    int rc;
    while ((rc = read_sub(fs, after + 1, id, item)) == 0 && (item->flags & MF_SUB_DYING)) after = *id;
    return rc;
}

int mf_sub_find(mf_fs_t* fs, const char* name, uint64_t* id) {
    mf_subvol_item_t item;
    uint64_t at = 0;
    int rc;
    while ((rc = mf_sub_next(fs, at, &at, &item)) == 0) {
        if (item.name_len != strlen(name) || memcmp(item.name, name, item.name_len) != 0) continue;
        *id = at;
        return 0;
    }
    return rc;
}

int mf_snapshot(mf_fs_t* fs, uint64_t from, const char* name, uint32_t flags, uint64_t* id) {
    mf_sub_t *s, *made = 0;
    size_t len = strlen(name);
    if (len == 0 || len > sizeof(s->item.name)) return -EINVAL;
    int rc = mf_sub_find(fs, name, id);
    if (rc != -ENOENT) return rc ? rc : -EEXIST;
    rc = mf_sub_get(fs, from, &s);
    if (rc == 0) rc = mf_begin(fs, 0, 0, 0);
    /* A node of the running transaction is changed in place, so it cannot be shared yet */
    if (rc == 0 && (s->dirty || mf_ptr_gen(&s->item.root) == fs->super.gen)) rc = mf_commit(fs);
    if (rc != 0) return rc;
    made = mf_malloc(sizeof(*made));
    if (!made) return -ENOMEM;
    memset(made, 0, sizeof(*made));
    made->item = s->item;
    made->id = fs->super.next_subvol;
    made->item.made = fs->super.gen;
    made->item.parent = from;
    made->item.fresh = made->item.quota_used = made->item.quota_fresh = 0;
    made->item.flags = flags & MF_SUB_READONLY;
    made->item.name_len = (uint8_t)len;
    memset(made->item.name, 0, sizeof(made->item.name));
    memcpy(made->item.name, name, len);
    rc = mf_ref_add(fs, mf_ptr_block(&made->item.root), 1);
    if (rc == 0) rc = mf_insert(fs, root_tree(fs), mf_key(made->id, MF_T_SUBVOL, 0), &made->item, sizeof(made->item));
    if (rc == 0) {
        fs->super.next_subvol++;
        made->next = fs->subs;
        fs->subs = made;
        *id = made->id;
    } else {
        mf_free(made);
    }
    return mf_end(fs, rc);
}

int mf_sub_set_quota(mf_fs_t* fs, uint64_t id, uint64_t used, uint64_t fresh) {
    mf_sub_t* s;
    int rc = mf_sub_get(fs, id, &s);
    if (rc == 0) rc = mf_begin(fs, 0, 0, 1);
    if (rc != 0) return rc;
    s->item.quota_used = used;
    s->item.quota_fresh = fresh;
    s->dirty = 1;
    return 0;
}

int mf_sub_delete(mf_fs_t* fs, uint64_t id) {
    mf_sub_t* s;
    if (id == 1) return -EBUSY; /* the first one is where the system lives until another is chosen */
    int rc = mf_sub_get(fs, id, &s);
    if (rc == 0) rc = mf_begin(fs, 0, 0, 1);
    if (rc != 0) return rc;
    s->item.flags = MF_SUB_DYING;
    s->dirty = 1;
    return 0;
}

int mf_sub_reap(mf_fs_t* fs, uint32_t steps) {
    mf_subvol_item_t item;
    uint64_t id = 0;
    int rc;
    while ((rc = read_sub(fs, id + 1, &id, &item)) == 0 && !(item.flags & MF_SUB_DYING)) { }
    if (rc != 0) return rc == -ENOENT ? 0 : rc;
    mf_sub_t* s;
    rc = mf_sub_get(fs, id, &s);
    if (rc != 0 && rc != -ENOENT) return rc;
    rc = mf_begin(fs, 0, 0, 1);
    if (rc != 0) return rc;
    s->dirty = 1;
    rc = mf_trim_tree(fs, mf_sub_tree(s), &steps);
    if (rc == 0) {
        for (mf_sub_t** at = &fs->subs; *at; at = &(*at)->next)
            if (*at == s) { *at = s->next; break; }
        mf_free(s);
        rc = mf_delete(fs, root_tree(fs), mf_key(id, MF_T_SUBVOL, 0));
        if (rc == 0) rc = 1; /* maybe another one */
    }
    return mf_end(fs, rc);
}
