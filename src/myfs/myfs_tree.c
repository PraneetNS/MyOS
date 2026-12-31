/* MyFS: blocks in memory and the trees. See myfs_core.h and docs/myfs.md */

#include "myfs_core.h"
#include "myfs_os.h"

/* ---- checksums and hashes ---- */

static uint32_t s_crc[8][256];

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0x82F63B78U : c >> 1;
        s_crc[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
        for (int t = 1; t < 8; t++) s_crc[t][i] = (s_crc[t - 1][i] >> 8) ^ s_crc[0][s_crc[t - 1][i] & 0xFF];
}

/* crc32c, eight bytes at a time */
uint32_t mf_crc(const void* data, uint32_t len) {
    const uint8_t* p = data;
    uint32_t c = ~0U;
    if (!s_crc[0][1]) crc_init();
    for (; len >= 8; len -= 8, p += 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        v ^= c;
        c = s_crc[7][v & 0xFF] ^ s_crc[6][(v >> 8) & 0xFF] ^ s_crc[5][(v >> 16) & 0xFF] ^ s_crc[4][(v >> 24) & 0xFF] ^
            s_crc[3][(v >> 32) & 0xFF] ^ s_crc[2][(v >> 40) & 0xFF] ^ s_crc[1][(v >> 48) & 0xFF] ^ s_crc[0][v >> 56];
    }
    while (len--) c = (c >> 8) ^ s_crc[0][(c ^ *p++) & 0xFF];
    return ~c;
}

#define ROTL(x, n) (((x) << (n)) | ((x) >> (64 - (n))))
#define SIPROUND do { \
    v0 += v1; v1 = ROTL(v1, 13); v1 ^= v0; v0 = ROTL(v0, 32); v2 += v3; v3 = ROTL(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = ROTL(v3, 21); v3 ^= v0; v2 += v1; v1 = ROTL(v1, 17); v1 ^= v2; v2 = ROTL(v2, 32); } while (0)

/* SipHash-2-4 with a key of this file system: nobody can prepare names that collide. The low bits are 0, for the slot. */
uint64_t mf_hash_name(const mf_fs_t* fs, const char* name, uint32_t len) {
    uint64_t k0, k1, last = (uint64_t)len << 56;
    memcpy(&k0, fs->super.hash_key, 8);
    memcpy(&k1, fs->super.hash_key + 8, 8);
    uint64_t v0 = k0 ^ 0x736f6d6570736575ULL, v1 = k1 ^ 0x646f72616e646f6dULL;
    uint64_t v2 = k0 ^ 0x6c7967656e657261ULL, v3 = k1 ^ 0x7465646279746573ULL;
    uint32_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t m;
        memcpy(&m, name + i, 8);
        v3 ^= m; SIPROUND; SIPROUND; v0 ^= m;
    }
    for (uint32_t k = 0; i + k < len; k++) last |= (uint64_t)(uint8_t)name[i + k] << (8 * k);
    v3 ^= last; SIPROUND; SIPROUND; v0 ^= last;
    v2 ^= 0xFF; SIPROUND; SIPROUND; SIPROUND; SIPROUND;
    return ((v0 ^ v1 ^ v2 ^ v3) << 6) & MF_OFFSET_MASK;
}

int mf_broken(mf_fs_t* fs, int rc, const char* why) {
    if (!fs->broken) mf_log("myfs: %s (error %d). Nothing more is written; the last committed state is intact\n", why, rc);
    if (!fs->broken) fs->broken = rc ? rc : -EIO;
    return rc;
}

/* ---- blocks in memory ---- */

void mf_list_add(mf_buf_t* head, mf_buf_t* b) { /* at the end */
    b->next = head;
    b->prev = head->prev;
    head->prev->next = b;
    head->prev = b;
}

void mf_list_del(mf_buf_t* b) {
    if (!b->next) return;
    b->prev->next = b->next;
    b->next->prev = b->prev;
    b->next = b->prev = 0;
}

static mf_buf_t** place(mf_fs_t* fs, uint64_t block) { return &fs->hash[block % MF_HASH]; }

static mf_buf_t* cached(mf_fs_t* fs, uint64_t block) {
    mf_buf_t* b = *place(fs, block);
    while (b && b->block != block) b = b->hash_next;
    return b;
}

static void unhash(mf_fs_t* fs, mf_buf_t* b) {
    for (mf_buf_t** at = place(fs, b->block); *at; at = &(*at)->hash_next)
        if (*at == b) { *at = b->hash_next; break; }
    b->hash_next = 0;
}

static void hash_it(mf_fs_t* fs, mf_buf_t* b) {
    b->hash_next = *place(fs, b->block);
    *place(fs, b->block) = b;
}

static void buf_free(mf_buf_t* b) {
    mf_free(b->data);
    mf_free(b);
}

/* Take a buffer out of all lists. Its memory goes when the last user is done. */
static void detach(mf_fs_t* fs, mf_buf_t* b) {
    unhash(fs, b);
    mf_list_del(b);
    if (b->dirty) fs->dirty_count--;
    else fs->clean_count--;
    b->dirty = 0;
    b->block = 0;
    if (b->pins == 0) buf_free(b);
}

int mf_buf_new(mf_fs_t* fs, mf_buf_t** out) {
    mf_buf_t* b = fs->lru.next;
    while (fs->clean_count >= fs->clean_max && b != &fs->lru) {
        mf_buf_t* next = b->next;
        if (b->pins == 0) detach(fs, b);
        b = next;
    }
    b = mf_malloc(sizeof(*b));
    if (!b) return -ENOMEM;
    memset(b, 0, sizeof(*b));
    b->data = mf_malloc(MF_BLOCK);
    if (!b->data) {
        mf_free(b);
        return -ENOMEM;
    }
    b->pins = 1;
    *out = b;
    return 0;
}

void mf_buf_put(mf_fs_t* fs, mf_buf_t* b) {
    if (!b || --b->pins) return;
    if (!b->next) { buf_free(b); return; } /* detached while in use */
    if (!b->dirty) { /* used last */
        mf_list_del(b);
        mf_list_add(&fs->lru, b);
    }
}

void mf_buf_forget(mf_fs_t* fs, uint64_t block) {
    mf_buf_t* b = cached(fs, block);
    if (b) detach(fs, b);
}

/* After a commit: its place and its contents are final */
void mf_make_clean(mf_fs_t* fs, mf_buf_t* b) {
    mf_list_del(b);
    b->dirty = 0;
    mf_list_add(&fs->lru, b);
    fs->clean_count++;
}

void mf_drop_all(mf_fs_t* fs) {
    mf_buf_t* head[3] = { &fs->lru, &fs->dirty, &fs->dirty_refs };
    for (int i = 0; i < 3; i++) {
        while (head[i]->next != head[i]) {
            mf_buf_t* b = head[i]->next;
            mf_list_del(b);
            if (b->pins) mf_log("myfs: block %llu is still in use\n", (unsigned long long)b->block);
            buf_free(b);
        }
    }
    memset(fs->hash, 0, sizeof(fs->hash));
    memset(fs->refs_hash, 0, sizeof(fs->refs_hash));
    fs->clean_count = fs->dirty_count = fs->dirty_refs_count = 0;
}

/* The checksum in the pointer finds damage. What is checked here in addition protects the kernel from
 * images that somebody made on purpose. */
static int node_ok(const mf_fs_t* fs, const mf_buf_t* b, const mf_ptr_t* p, int level) {
    const mf_node_t* n = b->node;
    if (n->magic != MF_NODE_MAGIC || n->level != level || n->block != mf_ptr_block(p) || n->gen != mf_ptr_gen(p)) return 0;
    if (memcmp(n->uuid, fs->super.uuid, 16) != 0) return 0;
    if (level > 0) {
        if (n->count == 0 || n->count > MF_FANOUT) return 0;
        const mf_child_t* c = mf_children(b);
        for (int i = 1; i < n->count; i++) if (mf_key_cmp(&c[i - 1].key, &c[i].key) >= 0) return 0;
        return 1;
    }
    if (n->count > MF_ROOM / sizeof(mf_item_t)) return 0;
    const mf_item_t* it = mf_items(b);
    uint32_t low = sizeof(mf_node_t) + n->count * sizeof(mf_item_t), sum = 0;
    if (n->data < low || n->data > MF_BLOCK) return 0;
    for (int i = 0; i < n->count; i++) {
        if (it[i].at < n->data || (uint32_t)it[i].at + it[i].len > MF_BLOCK || it[i].len > MF_ITEM_MAX) return 0;
        sum += it[i].len;
        mf_key_t a, c = it[i].key;
        if (i > 0 && (a = it[i - 1].key, mf_key_cmp(&a, &c) >= 0)) return 0;
    }
    return sum == MF_BLOCK - n->data;
}

static int read_buf(mf_fs_t* fs, const mf_ptr_t* p, mf_buf_t** out) {
    uint64_t block = mf_ptr_block(p), gen = mf_ptr_gen(p);
    if (block >= fs->super.blocks || block < MF_FIRST_DATA) return -EIO;
    mf_buf_t* b = cached(fs, block);
    if (b && b->gen == gen) {
        b->pins++;
        *out = b;
        return 1;
    }
    if (b) {
        if (b->dirty) return -EIO; /* a pointer to a block that is in use for something else */
        detach(fs, b);
    }
    int rc = mf_buf_new(fs, &b);
    if (rc != 0) return rc;
    rc = fs->dev.read(fs->dev.ctx, block, 1, b->data);
    if (rc == 0 && mf_crc(b->data, MF_BLOCK) != p->crc && !(fs->test_flags & MF_BUG_NO_CRC)) {
        mf_log("myfs: wrong checksum in block %llu (structure)\n", (unsigned long long)block);
        rc = -EIO;
    }
    if (rc != 0) {
        fs->bad_blocks++;
        buf_free(b);
        return rc;
    }
    b->block = block;
    b->gen = gen;
    *out = b;
    return 0;
}

static void keep(mf_fs_t* fs, mf_buf_t* b) {
    hash_it(fs, b);
    mf_list_add(&fs->lru, b);
    fs->clean_count++;
}

int mf_read_node(mf_fs_t* fs, const mf_ptr_t* p, int level, mf_buf_t** out) {
    mf_buf_t* b;
    int rc = read_buf(fs, p, &b);
    if (rc < 0) return rc;
    if (rc == 0) {
        if (!node_ok(fs, b, p, level)) {
            mf_log("myfs: block %llu is not the node it should be\n", (unsigned long long)mf_ptr_block(p));
            fs->bad_blocks++;
            buf_free(b);
            return -EIO;
        }
        b->level = (uint8_t)level;
        keep(fs, b);
    } else if (b->node->magic != MF_NODE_MAGIC || b->level != level) {
        mf_buf_put(fs, b);
        return -EIO;
    }
    *out = b;
    return 0;
}

int mf_read_refs(mf_fs_t* fs, const mf_ptr_t* p, int level, uint64_t index, mf_buf_t** out) {
    mf_buf_t* b;
    int rc = read_buf(fs, p, &b);
    if (rc < 0) return rc;
    if (rc == 0) {
        b->level = (uint8_t)level;
        b->index = index;
        keep(fs, b);
    }
    if (b->refs->magic != (level ? MF_RIDX_MAGIC : MF_REFS_MAGIC) || b->refs->level != (uint32_t)level || b->refs->index != index) {
        mf_log("myfs: block %llu is not the part of the reference table it should be\n", (unsigned long long)mf_ptr_block(p));
        mf_buf_put(fs, b);
        return -EIO;
    }
    *out = b;
    return 0;
}

/* ---- nodes ---- */

static uint32_t leaf_used(const mf_buf_t* b) {
    return b->node->count * (uint32_t)sizeof(mf_item_t) + MF_BLOCK - b->node->data;
}

/* Blocks that a subvolume refers to. A block counts as fresh if it was written since the subvolume was made. */
static void account(mf_tree_t t, uint64_t gen, int64_t n) {
    if (!t.sub) return;
    t.sub->item.used += (uint64_t)n;
    if (gen >= t.sub->item.made) t.sub->item.fresh += (uint64_t)n;
    t.sub->dirty = 1;
}

static void make_dirty(mf_fs_t* fs, mf_buf_t* b, uint64_t block) {
    mf_buf_forget(fs, block); /* what was there once */
    b->block = b->node->block = block;
    b->gen = b->node->gen = fs->super.gen;
    b->dirty = 1;
    hash_it(fs, b);
    mf_list_add(&fs->dirty, b);
    fs->dirty_count++;
}

static int new_node(mf_fs_t* fs, mf_tree_t t, int level, mf_buf_t** out) {
    mf_buf_t* b;
    uint64_t block;
    uint32_t got;
    int rc = mf_buf_new(fs, &b);
    if (rc != 0) return rc;
    rc = mf_alloc(fs, 1, &block, &got);
    if (rc != 0) {
        buf_free(b);
        return rc;
    }
    memset(b->data, 0, MF_BLOCK);
    b->node->magic = MF_NODE_MAGIC;
    b->node->level = b->level = (uint8_t)level;
    b->node->owner = t.sub ? t.sub->id : 0;
    b->node->data = MF_BLOCK;
    memcpy(b->node->uuid, fs->super.uuid, 16);
    make_dirty(fs, b, block);
    account(t, b->gen, 1);
    *out = b;
    return 0;
}

static mf_ptr_t ptr_to(const mf_buf_t* b) { return mf_make_ptr(b->block, b->gen, 0); } /* the commit fills in the checksum */

/* A changed node that nobody needs any more */
static int free_node(mf_fs_t* fs, mf_tree_t t, mf_buf_t* b) {
    int rc = mf_ref_drop(fs, b->block);
    account(t, b->gen, -1);
    detach(fs, b);
    return rc < 0 ? rc : 0;
}

/* Everything a node points to has one more user */
static int share_children(mf_fs_t* fs, const mf_buf_t* b) {
    int rc = 0;
    for (int i = 0; i < b->node->count && rc >= 0; i++) {
        if (b->level > 0) {
            rc = mf_ref_add(fs, mf_ptr_block(&mf_children(b)[i].ptr), 1);
        } else {
            mf_item_t* it = &mf_items(b)[i];
            mf_key_t key = it->key;
            if (mf_key_type(&key) != MF_T_EXTENT || !b->node->owner) continue;
            const mf_extent_t* e = (const mf_extent_t*)(b->data + it->at);
            rc = mf_ref_add(fs, e->block, e->count);
        }
    }
    return rc;
}

/* Before a change: *at becomes a node of this transaction, and *link, which points to it, follows */
static int cow(mf_fs_t* fs, mf_tree_t t, mf_buf_t** at, mf_ptr_t* link) {
    mf_buf_t *b = *at, *c;
    if (b->dirty) return 0;
    uint32_t count, got;
    uint64_t block;
    int rc = mf_ref_count(fs, b->block, &count);
    if (rc != 0) return rc;
    if (count == 0) return -EIO;
    fs->changed = 1;
    rc = mf_buf_new(fs, &c);
    if (rc != 0) return rc;
    if ((fs->test_flags & MF_BUG_IN_PLACE) && count == 1) {
        block = b->block;
    } else {
        rc = mf_alloc(fs, 1, &block, &got);
        if (rc == 0 && count > 1) rc = share_children(fs, b);
        if (rc == 0) rc = mf_ref_drop(fs, b->block);
        if (rc < 0) {
            buf_free(c);
            return rc;
        }
    }
    memcpy(c->data, b->data, MF_BLOCK);
    c->level = b->level;
    c->node->owner = t.sub ? t.sub->id : 0;
    account(t, b->gen, -1);
    make_dirty(fs, c, block);
    account(t, c->gen, 1);
    *link = ptr_to(c);
    mf_buf_put(fs, b);
    *at = c;
    return 0;
}

/* ---- searching ---- */

void mf_release(mf_fs_t* fs, mf_path_t* p) {
    for (int i = 0; i < MF_LEVELS; i++) {
        if (p->n[i]) mf_buf_put(fs, p->n[i]);
        p->n[i] = 0;
    }
}

mf_item_t* mf_item(const mf_path_t* p) { return &mf_items(p->n[0])[p->slot[0]]; }
void* mf_item_data(const mf_path_t* p) { return p->n[0]->data + mf_item(p)->at; }

static int find_child(const mf_buf_t* b, const mf_key_t* key) { /* the last with a key of at most `key`, or the first */
    const mf_child_t* c = mf_children(b);
    int lo = 0, hi = b->node->count;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (mf_key_cmp(&c[mid].key, key) <= 0) lo = mid;
        else hi = mid;
    }
    return lo;
}

static int find_item(const mf_buf_t* b, const mf_key_t* key, int* found) { /* the first with a key of at least `key` */
    const mf_item_t* it = mf_items(b);
    int lo = 0, hi = b->node->count;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        mf_key_t k = it[mid].key;
        if (mf_key_cmp(&k, key) < 0) lo = mid + 1;
        else hi = mid;
    }
    mf_key_t k = { 0, 0 };
    if (lo < b->node->count) k = it[lo].key;
    *found = lo < b->node->count && mf_key_cmp(&k, key) == 0;
    return lo;
}

int mf_search(mf_fs_t* fs, mf_tree_t t, mf_key_t key, int want_cow, mf_path_t* p) {
    memset(p, 0, sizeof(*p));
    mf_ptr_t* link = t.root;
    if (*t.level >= MF_LEVELS) return -EIO;
    p->levels = *t.level + 1;
    for (int l = *t.level;; l--) {
        int rc = mf_read_node(fs, link, l, &p->n[l]);
        if (rc == 0 && want_cow) rc = cow(fs, t, &p->n[l], link);
        if (rc != 0) {
            mf_release(fs, p);
            return rc;
        }
        if (l == 0) break;
        p->slot[l] = find_child(p->n[l], &key);
        link = &mf_children(p->n[l])[p->slot[l]].ptr;
    }
    int found;
    p->slot[0] = find_item(p->n[0], &key, &found);
    return found;
}

/* The next or the previous leaf. 1, or 0 and a released path */
static int step_leaf(mf_fs_t* fs, mf_path_t* p, int dir) {
    int l = 1;
    while (l < p->levels && (dir > 0 ? p->slot[l] + 1 >= p->n[l]->node->count : p->slot[l] == 0)) l++;
    if (l >= p->levels) {
        mf_release(fs, p);
        return 0;
    }
    p->slot[l] += dir;
    while (l > 0) {
        mf_buf_t* b;
        int rc = mf_read_node(fs, &mf_children(p->n[l])[p->slot[l]].ptr, l - 1, &b);
        if (rc != 0) {
            mf_release(fs, p);
            return rc;
        }
        l--;
        mf_buf_put(fs, p->n[l]);
        p->n[l] = b;
        p->slot[l] = dir > 0 ? 0 : b->node->count - 1;
    }
    return 1;
}

int mf_next_leaf(mf_fs_t* fs, mf_path_t* p) { return step_leaf(fs, p, 1); }

int mf_seek(mf_fs_t* fs, mf_tree_t t, mf_key_t key, mf_path_t* p) {
    int rc = mf_search(fs, t, key, 0, p);
    if (rc < 0) return rc;
    while (p->slot[0] >= p->n[0]->node->count) {
        rc = step_leaf(fs, p, 1);
        if (rc <= 0) return rc;
    }
    return 1;
}

int mf_seek_back(mf_fs_t* fs, mf_tree_t t, mf_key_t key, mf_path_t* p) {
    int rc = mf_search(fs, t, key, 0, p);
    if (rc != 0) return rc;
    p->slot[0]--;
    while (p->slot[0] < 0) {
        rc = step_leaf(fs, p, -1);
        if (rc <= 0) return rc;
    }
    return 1;
}

/* ---- changing ---- */

static void leaf_add(mf_buf_t* b, int slot, mf_key_t key, const void* data, uint32_t len) {
    mf_item_t* it = mf_items(b);
    memmove(it + slot + 1, it + slot, (size_t)(b->node->count - slot) * sizeof(*it));
    b->node->data -= len;
    if (data) memcpy(b->data + b->node->data, data, len);
    else memset(b->data + b->node->data, 0, len);
    it[slot].key = key;
    it[slot].at = (uint16_t)b->node->data;
    it[slot].len = (uint16_t)len;
    b->node->count++;
}

static void leaf_remove(mf_buf_t* b, int slot) {
    mf_item_t* it = mf_items(b);
    uint32_t at = it[slot].at, len = it[slot].len, low = b->node->data;
    memmove(b->data + low + len, b->data + low, at - low);
    b->node->data += len;
    b->node->count--;
    memmove(it + slot, it + slot + 1, (size_t)(b->node->count - slot) * sizeof(*it));
    for (int i = 0; i < b->node->count; i++) if (len && it[i].at < at) it[i].at = (uint16_t)(it[i].at + len);
}

static mf_key_t first_key(const mf_buf_t* b) { return b->level ? mf_children(b)[0].key : mf_items(b)[0].key; }

static void child_add(mf_buf_t* b, int slot, mf_key_t key, mf_ptr_t ptr) {
    mf_child_t* c = mf_children(b);
    memmove(c + slot + 1, c + slot, (size_t)(b->node->count - slot) * sizeof(*c));
    c[slot].key = key;
    c[slot].ptr = ptr;
    b->node->count++;
}

static void child_remove(mf_buf_t* b, int slot) {
    mf_child_t* c = mf_children(b);
    b->node->count--;
    memmove(c + slot, c + slot + 1, (size_t)(b->node->count - slot) * sizeof(*c));
}

/* `fresh` is a new node right of the one on the path at level l - 1 */
static int add_to_parent(mf_fs_t* fs, mf_tree_t t, mf_path_t* p, int l, const mf_buf_t* fresh) {
    mf_key_t key = first_key(fresh);
    mf_buf_t* b;
    int rc;
    if (l > *t.level) { /* one level more */
        if (l >= MF_LEVELS) return -EFBIG;
        rc = new_node(fs, t, l, &b);
        if (rc != 0) return rc;
        child_add(b, 0, first_key(p->n[l - 1]), ptr_to(p->n[l - 1]));
        *t.level = (uint8_t)l;
        *t.root = ptr_to(b);
        p->n[l] = b;
        p->slot[l] = 0;
        p->levels = l + 1;
    }
    b = p->n[l];
    int slot = p->slot[l] + 1, count = b->node->count;
    if (count < (int)MF_FANOUT) {
        child_add(b, slot, key, ptr_to(fresh));
        return 0;
    }
    mf_buf_t* right;
    rc = new_node(fs, t, l, &right);
    if (rc != 0) return rc;
    int from = slot == count ? count : count / 2; /* growing at the end: leave full nodes behind */
    memcpy(mf_children(right), mf_children(b) + from, (size_t)(count - from) * sizeof(mf_child_t));
    right->node->count = (uint16_t)(count - from);
    b->node->count = (uint16_t)from;
    if (slot > from || from == count) child_add(right, slot - from, key, ptr_to(fresh));
    else child_add(b, slot, key, ptr_to(fresh));
    rc = add_to_parent(fs, t, p, l + 1, right);
    mf_buf_put(fs, right);
    return rc;
}

int mf_insert(mf_fs_t* fs, mf_tree_t t, mf_key_t key, const void* data, uint32_t len) {
    mf_path_t p;
    if (len > MF_ITEM_MAX) return -EINVAL;
    int rc = mf_search(fs, t, key, 1, &p);
    if (rc < 0) return rc;
    if (rc == 1) { /* the callers look first */
        mf_release(fs, &p);
        return -EEXIST;
    }
    mf_buf_t* b = p.n[0];
    int slot = p.slot[0], count = b->node->count;
    for (int l = 1; l < p.levels; l++) { /* a new lowest key */
        mf_child_t* c = &mf_children(p.n[l])[p.slot[l]];
        if (mf_key_cmp(&key, &c->key) < 0) c->key = key;
    }
    const uint32_t need = len + sizeof(mf_item_t);
    if (leaf_used(b) + need <= MF_ROOM) {
        leaf_add(b, slot, key, data, len);
        mf_release(fs, &p);
        return 0;
    }

    /* Where to split, with the new item in its place: as even as possible; at the end, leave the full leaf as it is */
    const mf_item_t* it = mf_items(b);
    uint32_t total = leaf_used(b) + need, left = 0, best = ~0U;
    int split = count;
    if (slot < count) {
        for (int i = 0; i < count; i++) {
            left += i == slot ? need : it[i < slot ? i : i - 1].len + (uint32_t)sizeof(mf_item_t);
            uint32_t right = total - left, d = left > right ? left - right : right - left;
            if (left <= MF_ROOM && right <= MF_ROOM && d < best) {
                best = d;
                split = i + 1;
            }
        }
    }
    mf_buf_t* r;
    rc = new_node(fs, t, 0, &r);
    if (rc != 0) {
        mf_release(fs, &p);
        return rc;
    }
    int from = split <= slot ? split : split - 1; /* first of the old items that moves */
    for (int i = from; i < count; i++) leaf_add(r, i - from, it[i].key, b->data + it[i].at, it[i].len);
    while (b->node->count > from) leaf_remove(b, b->node->count - 1);
    if (split <= slot) leaf_add(r, slot - split, key, data, len);
    else leaf_add(b, slot, key, data, len);
    rc = add_to_parent(fs, t, &p, 1, r);
    mf_buf_put(fs, r);
    mf_release(fs, &p);
    return rc;
}

/* The node at level l has few items or none: remove it or join it with a neighbour. p is not valid afterwards, only its pins. */
static int shrink(mf_fs_t* fs, mf_tree_t t, mf_path_t* p, int l) {
    mf_buf_t* b = p->n[l];
    int rc;
    if (l == *t.level) { /* the root */
        while (*t.level > 0 && b->node->count == 1) { /* one level less */
            mf_ptr_t only = mf_children(b)[0].ptr;
            mf_buf_t* child;
            rc = mf_read_node(fs, &only, *t.level - 1, &child);
            if (rc != 0) return rc == -EIO ? 0 : rc; /* damaged: stay as it is */
            rc = free_node(fs, t, b);
            if (rc != 0) { mf_buf_put(fs, child); return rc; }
            *t.root = only;
            --*t.level;
            mf_buf_put(fs, p->n[l]);
            p->n[l] = b = child;
        }
        return 0;
    }
    mf_buf_t* parent = p->n[l + 1];
    int slot = p->slot[l + 1];
    if (b->node->count == 0) {
        rc = free_node(fs, t, b);
        if (rc != 0) return rc;
        child_remove(parent, slot);
        if (parent->node->count == 0) {
            if (l + 1 != *t.level) return shrink(fs, t, p, l + 1);
            rc = free_node(fs, t, parent); /* the tree is empty */
            return rc != 0 ? rc : mf_new_root(fs, t);
        }
        return shrink(fs, t, p, l + 1);
    }
    if (l ? b->node->count >= MF_FANOUT / 4 : leaf_used(b) >= MF_ROOM / 4) return 0;
    if (parent->node->count < 2) return 0;
    int other = slot + 1 < parent->node->count ? slot + 1 : slot - 1;
    mf_buf_t* n;
    rc = mf_read_node(fs, &mf_children(parent)[other].ptr, l, &n);
    if (rc != 0) return rc == -EIO ? 0 : rc; /* the neighbour is damaged: do without it */
    if (l ? b->node->count + n->node->count > (int)MF_FANOUT : leaf_used(b) + leaf_used(n) > MF_ROOM) {
        mf_buf_put(fs, n);
        return 0;
    }
    rc = cow(fs, t, &n, &mf_children(parent)[other].ptr);
    if (rc != 0) { mf_buf_put(fs, n); return rc; }
    mf_buf_t *left = other > slot ? b : n, *right = other > slot ? n : b;
    if (l) {
        memcpy(mf_children(left) + left->node->count, mf_children(right), right->node->count * sizeof(mf_child_t));
        left->node->count = (uint16_t)(left->node->count + right->node->count);
    } else {
        const mf_item_t* it = mf_items(right);
        for (int i = 0; i < right->node->count; i++) leaf_add(left, left->node->count, it[i].key, right->data + it[i].at, it[i].len);
    }
    rc = free_node(fs, t, right);
    mf_buf_put(fs, n);
    child_remove(parent, other > slot ? other : slot);
    return rc != 0 ? rc : shrink(fs, t, p, l + 1);
}

int mf_delete(mf_fs_t* fs, mf_tree_t t, mf_key_t key) {
    mf_path_t p;
    int rc = mf_search(fs, t, key, 0, &p); /* do not change anything if it is not there */
    if (rc < 0) return rc;
    mf_release(fs, &p);
    if (rc == 0) return -ENOENT;
    rc = mf_search(fs, t, key, 1, &p);
    if (rc < 0) return rc;
    leaf_remove(p.n[0], p.slot[0]);
    rc = shrink(fs, t, &p, 0);
    mf_release(fs, &p);
    return rc;
}

int mf_replace(mf_fs_t* fs, mf_tree_t t, mf_key_t key, const void* data, uint32_t len) {
    mf_path_t p;
    int rc = mf_search(fs, t, key, 0, &p);
    if (rc < 0) return rc;
    if (rc == 0) {
        mf_release(fs, &p);
        return mf_insert(fs, t, key, data, len);
    }
    int same = mf_item(&p)->len == len;
    mf_release(fs, &p);
    if (!same) {
        rc = mf_delete(fs, t, key);
        return rc != 0 ? rc : mf_insert(fs, t, key, data, len);
    }
    rc = mf_search(fs, t, key, 1, &p);
    if (rc < 0) return rc;
    memcpy(mf_item_data(&p), data, len);
    mf_release(fs, &p);
    return 0;
}

int mf_new_root(mf_fs_t* fs, mf_tree_t t) {
    mf_buf_t* b;
    int rc = new_node(fs, t, 0, &b);
    if (rc != 0) return rc;
    *t.level = 0;
    *t.root = ptr_to(b);
    mf_buf_put(fs, b);
    return 0;
}

/* ---- deleting a whole tree, in pieces ---- */

/* 0: the node and everything below it is gone. 1: *link points to what is left. */
static int trim(mf_fs_t* fs, mf_tree_t t, mf_ptr_t* link, int level, uint32_t* steps) {
    uint32_t count;
    int rc = mf_ref_count(fs, mf_ptr_block(link), &count);
    if (rc != 0) return rc;
    if (count > 1) { /* others need it, and all below */
        rc = mf_ref_drop(fs, mf_ptr_block(link));
        return rc < 0 ? rc : 0;
    }
    if (*steps == 0) return 1;
    --*steps;
    mf_buf_t* b;
    rc = mf_read_node(fs, link, level, &b);
    if (rc == -EIO) { /* what it pointed to cannot be found: fsck gives those blocks back */
        mf_log("myfs: a damaged node is skipped while deleting\n");
        rc = mf_ref_drop(fs, mf_ptr_block(link));
        return rc < 0 ? rc : 0;
    }
    if (rc != 0) return rc;
    int left = b->node->count;
    const int all = left;
    if (level == 0) {
        for (int i = 0; i < all && rc >= 0; i++) {
            mf_key_t key = mf_items(b)[i].key;
            if (mf_key_type(&key) != MF_T_EXTENT) continue;
            const mf_extent_t* e = (const mf_extent_t*)(b->data + mf_items(b)[i].at);
            for (uint32_t k = 0; k < e->count && rc >= 0; k++) rc = mf_ref_drop(fs, e->block + k);
        }
        left = 0;
    } else {
        for (; left > 0; left--) {
            mf_ptr_t child = mf_children(b)[left - 1].ptr;
            const mf_ptr_t before = child;
            rc = trim(fs, t, &child, level - 1, steps);
            if (rc < 0) break;
            if (rc == 0) continue;
            if (left == all && memcmp(&child, &before, sizeof(child)) == 0) { /* nothing done here */
                mf_buf_put(fs, b);
                return 1;
            }
            rc = cow(fs, t, &b, link);
            if (rc != 0) break;
            b->node->count = (uint16_t)left;
            mf_children(b)[left - 1].ptr = child;
            mf_buf_put(fs, b);
            return 1;
        }
    }
    const uint64_t block = b->block;
    mf_buf_put(fs, b);
    if (rc < 0) return rc;
    rc = mf_ref_drop(fs, block);
    mf_buf_forget(fs, block);
    return rc < 0 ? rc : 0;
}

int mf_trim_tree(mf_fs_t* fs, mf_tree_t t, uint32_t* steps) { return trim(fs, t, t.root, *t.level, steps); }
