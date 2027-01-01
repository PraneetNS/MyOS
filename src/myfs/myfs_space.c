/*
 * MyFS: which blocks are in use. A table with one count per block. Its changed parts live in
 * memory and get their place on the disk in the commit.
 *
 * A block may be given out if it is free now and was free in the last two committed states.
 * Their tables are on the disk, untouched, so the rule needs no extra list and also holds
 * after a restart. It is the reason why a crash can never damage these two states.
 */

#include "myfs_core.h"
#include "myfs_os.h"

#define COMMIT_SPARE 32 /* for the root tree and what the commit itself changes */

static uint32_t* counts(const mf_buf_t* b) { return (uint32_t*)(b->data + sizeof(mf_refs_t)); }
static mf_ptr_t* pointers(const mf_buf_t* b) { return (mf_ptr_t*)(b->data + sizeof(mf_refs_t)); }

/* A part of the table of a committed state. 0 in *out: all blocks there are free. */
int mf_refs_buf(mf_fs_t* fs, const mf_super_t* from, int level, uint64_t index, mf_buf_t** out) {
    *out = 0;
    if (from->gen == 0) return 0;
    mf_ptr_t p = from->refs;
    for (int l = from->refs_level;; l--) {
        uint64_t at = index;
        for (int k = level; k < l; k++) at /= MF_RIDX;
        if (mf_ptr_block(&p) == 0) return 0;
        mf_buf_t* b;
        int rc = mf_read_refs(fs, &p, l, at, &b);
        if (rc != 0) return rc;
        if (l == level) {
            *out = b;
            return 0;
        }
        uint64_t below = index;
        for (int k = level; k < l - 1; k++) below /= MF_RIDX;
        p = pointers(b)[below % MF_RIDX];
        mf_buf_put(fs, b);
    }
}

static mf_buf_t** place(mf_fs_t* fs, int level, uint64_t index) { return &fs->refs_hash[(index * 8 + (uint64_t)level) % MF_HASH]; }

static mf_buf_t* changed_part(mf_fs_t* fs, int level, uint64_t index) {
    mf_buf_t* b = *place(fs, level, index);
    while (b && (b->index != index || b->level != level)) b = b->hash_next;
    return b;
}

/* A part of the table that can be changed. The list of these keeps it, so there is no pin. */
int mf_refs_change(mf_fs_t* fs, int level, uint64_t index, mf_buf_t** out) {
    mf_buf_t *b = changed_part(fs, level, index), *was;
    *out = b;
    if (b) return 0;
    int rc = mf_refs_buf(fs, &fs->old[0], level, index, &was);
    if (rc != 0) return rc;
    rc = mf_buf_new(fs, &b);
    if (rc != 0) {
        if (was) mf_buf_put(fs, was);
        return rc;
    }
    if (was) memcpy(b->data, was->data, MF_BLOCK);
    else memset(b->data, 0, MF_BLOCK);
    if (was) mf_buf_put(fs, was);
    b->refs->magic = level ? MF_RIDX_MAGIC : MF_REFS_MAGIC;
    b->refs->level = (uint32_t)level;
    b->refs->index = index;
    b->level = (uint8_t)level;
    b->index = index;
    b->dirty = 1;
    b->pins = 0;
    b->hash_next = *place(fs, level, index);
    *place(fs, level, index) = b;
    mf_list_add(&fs->dirty_refs, b);
    fs->dirty_refs_count++;
    *out = b;
    mf_buf_t* above;
    return level < fs->super.refs_level ? mf_refs_change(fs, level + 1, index / MF_RIDX, &above) : 0;
}

int mf_ref_count(mf_fs_t* fs, uint64_t block, uint32_t* count) {
    *count = 0;
    if (block >= fs->super.blocks) return -EIO;
    mf_buf_t* b = changed_part(fs, 0, block / MF_COUNTS);
    if (b) {
        *count = counts(b)[block % MF_COUNTS];
        return 0;
    }
    int rc = mf_refs_buf(fs, &fs->old[0], 0, block / MF_COUNTS, &b);
    if (rc != 0 || !b) return rc;
    *count = counts(b)[block % MF_COUNTS];
    mf_buf_put(fs, b);
    return 0;
}

int mf_ref_add(mf_fs_t* fs, uint64_t block, uint32_t n) {
    for (uint32_t i = 0; i < n; i++, block++) {
        mf_buf_t* b;
        if (block >= fs->super.blocks) return -EIO;
        fs->changed = 1;
        int rc = mf_refs_change(fs, 0, block / MF_COUNTS, &b);
        if (rc != 0) return rc;
        uint32_t* c = &counts(b)[block % MF_COUNTS];
        if (*c == 0 || *c == ~0U) return -EIO; /* the table is wrong */
        ++*c;
    }
    return 0;
}

int mf_ref_drop(mf_fs_t* fs, uint64_t block) {
    mf_buf_t *b, *was;
    if (block >= fs->super.blocks) return -EIO;
    fs->changed = 1;
    int rc = mf_refs_change(fs, 0, block / MF_COUNTS, &b);
    if (rc != 0) return rc;
    uint32_t* c = &counts(b)[block % MF_COUNTS];
    if (*c == 0) return -EIO;
    if (--*c) return 0;
    fs->super.free++;
    rc = mf_refs_buf(fs, &fs->old[0], 0, block / MF_COUNTS, &was);
    if (rc != 0) return rc;
    if (was) {
        if (counts(was)[block % MF_COUNTS]) fs->pinned_now++;
        mf_buf_put(fs, was);
    }
    return 1;
}

/* Blocks that can be given out, less what the commit will need */
int64_t mf_available(const mf_fs_t* fs) {
    return (int64_t)fs->super.free - (int64_t)fs->pinned_now - (int64_t)fs->pinned_old - fs->dirty_refs_count - COMMIT_SPARE;
}

int mf_alloc(mf_fs_t* fs, uint32_t want, uint64_t* block, uint32_t* got) {
    static const uint32_t none[MF_COUNTS];
    const uint64_t parts = (fs->super.blocks + MF_COUNTS - 1) / MF_COUNTS, first = fs->hint / MF_COUNTS;
    uint64_t best = 0;
    uint32_t best_len = 0;
    fs->changed = 1;
    for (uint64_t i = 0; i <= parts && best_len < want; i++) {
        if (i > 16 && best_len > 0) break; /* a short piece here is better than a long search */
        const uint64_t part = (first + i) % parts;
        mf_buf_t *now = changed_part(fs, 0, part), *a = 0, *b = 0, *c = 0;
        int rc = now ? 0 : mf_refs_buf(fs, &fs->old[0], 0, part, &c);
        if (rc == 0) rc = mf_refs_buf(fs, &fs->old[0], 0, part, &a);
        if (rc == 0) rc = mf_refs_buf(fs, &fs->old[1], 0, part, &b);
        if (rc == 0) {
            const uint32_t *n = now ? counts(now) : c ? counts(c) : none, *o = a ? counts(a) : none, *p = b ? counts(b) : none;
            if (fs->test_flags & MF_BUG_EARLY_REUSE) o = p = none;
            uint32_t end = part == parts - 1 ? (uint32_t)(fs->super.blocks - part * MF_COUNTS) : (uint32_t)MF_COUNTS;
            uint32_t run = 0;
            for (uint32_t k = i == 0 ? (uint32_t)(fs->hint % MF_COUNTS) : 0; k < end && best_len < want; k++) {
                run = (n[k] | o[k] | p[k]) == 0 ? run + 1 : 0;
                if (run > best_len) {
                    best_len = run;
                    best = part * MF_COUNTS + k + 1 - run;
                }
            }
        }
        if (a) mf_buf_put(fs, a);
        if (b) mf_buf_put(fs, b);
        if (c) mf_buf_put(fs, c);
        if (rc != 0) return rc;
    }
    if (best_len == 0) return -ENOSPC;
    mf_buf_t* b;
    int rc = mf_refs_change(fs, 0, best / MF_COUNTS, &b);
    if (rc != 0) return rc;
    for (uint32_t i = 0; i < best_len; i++) counts(b)[best % MF_COUNTS + i] = 1;
    fs->super.free -= best_len;
    fs->hint = best + best_len < fs->super.blocks ? best + best_len : 0;
    *block = best;
    *got = best_len;
    return 0;
}

int mf_used_counts(mf_fs_t* fs, uint64_t part, uint32_t used[]) {
    memset(used, 0, MF_COUNTS * sizeof(*used));
    for (int i = 0; i < (fs->test_flags & MF_BUG_TRIM ? 1 : 3); i++) {
        mf_buf_t *changed = i == 0 ? changed_part(fs, 0, part) : 0, *b = 0;
        int rc = changed ? 0 : mf_refs_buf(fs, &fs->old[i == 2], 0, part, &b);
        if (rc != 0) return rc;
        const uint32_t* c = changed ? counts(changed) : b ? counts(b) : 0;
        for (uint32_t k = 0; c && k < MF_COUNTS; k++) used[k] |= c[k];
        if (b) mf_buf_put(fs, b);
    }
    return 0;
}

/* Blocks that are free in the last state but not in the one before. Parts that both share are skipped. */
static int compare(mf_fs_t* fs, mf_ptr_t now, mf_ptr_t was, int level, uint64_t index, uint64_t* pinned) {
    if (memcmp(&now, &was, sizeof(now)) == 0 || mf_ptr_block(&was) == 0) return 0;
    mf_buf_t *n = 0, *w = 0;
    int rc = mf_read_refs(fs, &was, level, index, &w);
    if (rc == 0 && mf_ptr_block(&now)) rc = mf_read_refs(fs, &now, level, index, &n);
    if (rc == 0 && level == 0) {
        for (uint32_t i = 0; i < MF_COUNTS; i++) if (counts(w)[i] && !(n && counts(n)[i])) ++*pinned;
    } else if (rc == 0) {
        const mf_ptr_t zero = { 0, 0, 0 };
        for (uint32_t i = 0; i < MF_RIDX && rc == 0; i++)
            rc = compare(fs, n ? pointers(n)[i] : zero, pointers(w)[i], level - 1, index * MF_RIDX + i, pinned);
    }
    if (n) mf_buf_put(fs, n);
    if (w) mf_buf_put(fs, w);
    return rc;
}

int mf_count_pinned(mf_fs_t* fs, uint64_t* pinned) {
    *pinned = 0;
    return fs->old[1].gen == 0 ? 0 : compare(fs, fs->old[0].refs, fs->old[1].refs, fs->super.refs_level, 0, pinned);
}
