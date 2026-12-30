/* MyFS: files, folders, links and attributes. Each function that changes something is one or more operations
 * from mf_begin to mf_end; a commit can only fall between them. */

#include "myfs_core.h"
#include "myfs_os.h"

#define FMT     0170000U
#define DIR     0040000U
#define REG     0100000U
#define LNK     0120000U
#define IS(i, kind) (((i)->mode & FMT) == (kind))
#define SLOT_MASK ((uint64_t)MF_NAME_SLOTS - 1)

/* ---- inodes ---- */

/* An item of at most `max` bytes. Its length, or -ENOENT */
static int get_item(mf_fs_t* fs, mf_sub_t* s, mf_key_t key, void* buf, uint32_t max) {
    mf_path_t p;
    int rc = mf_search(fs, mf_sub_tree(s), key, 0, &p);
    if (rc < 0) return rc;
    if (rc == 0) {
        rc = -ENOENT;
    } else if (mf_item(&p)->len > max) {
        rc = -EIO;
    } else {
        rc = mf_item(&p)->len;
        memcpy(buf, mf_item_data(&p), (size_t)rc);
    }
    mf_release(fs, &p);
    return rc;
}

static int get_inode(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* i) {
    int rc = get_item(fs, s, mf_key(ino, MF_T_INODE, 0), i, sizeof(*i));
    return rc < 0 ? rc : rc == sizeof(*i) ? 0 : -EIO;
}

static int put_inode(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const mf_inode_t* i) {
    return mf_replace(fs, mf_sub_tree(s), mf_key(ino, MF_T_INODE, 0), i, sizeof(*i));
}

static mf_time_t now(mf_fs_t* fs) { return fs->dev.now(fs->dev.ctx); }

int mf_getattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* out) { return get_inode(fs, s, ino, out); }

int mf_setattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const mf_inode_t* from, uint32_t what) {
    mf_inode_t i;
    int rc = mf_begin(fs, s, 0, 0);
    if (rc != 0) return rc;
    rc = get_inode(fs, s, ino, &i);
    if (rc == 0) {
        if (what & MF_SET_MODE) i.mode = (i.mode & FMT) | (from->mode & 07777);
        if (what & MF_SET_UID) i.uid = from->uid;
        if (what & MF_SET_GID) i.gid = from->gid;
        if (what & MF_SET_ATIME) i.atime = from->atime;
        if (what & MF_SET_MTIME) i.mtime = from->mtime;
        i.ctime = now(fs);
        rc = put_inode(fs, s, ino, &i);
    }
    return mf_end(fs, rc);
}

/* ---- names ---- */

static int check_name(const char* name, uint32_t* len) {
    size_t n = strlen(name);
    if (n == 0) return -ENOENT;
    if (n > MF_NAME_MAX) return -ENAMETOOLONG;
    if (memchr(name, '/', n) || (name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')))) return -EINVAL;
    *len = (uint32_t)n;
    return 0;
}

/* The entry at *at in a names item, and *at moved behind it. 0 at the end or if it is damaged. */
static int next_name(const uint8_t* item, uint32_t len, uint32_t* at, mf_name_t* e, const char** name) {
    if (*at + sizeof(*e) > len) return 0;
    memcpy(e, item + *at, sizeof(*e));
    if (e->len == 0 || *at + sizeof(*e) + e->len > len || e->slot >= MF_NAME_SLOTS) return 0;
    *name = (const char*)item + *at + sizeof(*e);
    *at += (uint32_t)sizeof(*e) + e->len;
    return 1;
}

int mf_lookup(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint64_t* ino, uint8_t* type) {
    uint32_t len;
    int rc = check_name(name, &len);
    if (rc != 0) return rc;
    mf_path_t p;
    rc = mf_search(fs, mf_sub_tree(s), mf_key(dir, MF_T_NAME, mf_hash_name(fs, name, len)), 0, &p);
    if (rc < 0) return rc;
    int found = -ENOENT;
    if (rc == 1) {
        mf_name_t e;
        const char* n;
        for (uint32_t at = 0; next_name(mf_item_data(&p), mf_item(&p)->len, &at, &e, &n);) {
            if (e.len != len || memcmp(n, name, len) != 0) continue;
            *ino = e.ino;
            if (type) *type = e.type;
            found = 0;
            break;
        }
    }
    mf_release(fs, &p);
    return found;
}

/* Is there room for one more name with this hash? Asked before anything is changed. */
static int room_for_name(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name) {
    uint32_t len = (uint32_t)strlen(name), names = 0;
    mf_path_t p;
    int rc = mf_search(fs, mf_sub_tree(s), mf_key(dir, MF_T_NAME, mf_hash_name(fs, name, len)), 0, &p);
    if (rc < 0) return rc;
    if (rc == 1) {
        mf_name_t e;
        const char* n;
        for (uint32_t at = 0; next_name(mf_item_data(&p), mf_item(&p)->len, &at, &e, &n);) names++;
        rc = mf_item(&p)->len + sizeof(mf_name_t) + len > MF_ITEM_MAX || names >= MF_NAME_SLOTS ? -ENOSPC : 0;
    }
    mf_release(fs, &p);
    return rc;
}

static int add_name(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint64_t ino, uint8_t type) {
    const uint32_t len = (uint32_t)strlen(name);
    const mf_key_t key = mf_key(dir, MF_T_NAME, mf_hash_name(fs, name, len));
    uint8_t* item = mf_malloc(MF_ITEM_MAX);
    if (!item) return -ENOMEM;
    int rc = get_item(fs, s, key, item, MF_ITEM_MAX), old = rc < 0 ? 0 : rc;
    if (rc >= 0 || rc == -ENOENT) {
        uint64_t used = 0;
        mf_name_t e;
        const char* n;
        for (uint32_t at = 0; next_name(item, (uint32_t)old, &at, &e, &n);) used |= 1ULL << e.slot;
        e = (mf_name_t){ .ino = ino, .type = type, .slot = 0, .len = (uint8_t)len };
        while (used & (1ULL << e.slot)) e.slot++;
        memcpy(item + old, &e, sizeof(e));
        memcpy(item + old + sizeof(e), name, len);
        rc = mf_replace(fs, mf_sub_tree(s), key, item, (uint32_t)old + (uint32_t)sizeof(e) + len);
    }
    mf_free(item);
    return rc;
}

/* Remove a name, or with `ino` let it stand for something else */
static int change_name(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint64_t ino, uint8_t type) {
    const uint32_t len = (uint32_t)strlen(name);
    const mf_key_t key = mf_key(dir, MF_T_NAME, mf_hash_name(fs, name, len));
    uint8_t* item = mf_malloc(MF_ITEM_MAX);
    if (!item) return -ENOMEM;
    int rc = get_item(fs, s, key, item, MF_ITEM_MAX);
    if (rc >= 0) {
        const uint32_t size = (uint32_t)rc;
        uint32_t at = 0, from = 0;
        mf_name_t e;
        const char* n;
        rc = -ENOENT;
        for (; next_name(item, size, &at, &e, &n); from = at) {
            if (e.len != len || memcmp(n, name, len) != 0) continue;
            uint32_t left = size;
            if (ino) {
                e.ino = ino;
                e.type = type;
                memcpy(item + from, &e, sizeof(e));
            } else {
                memmove(item + from, item + at, size - at);
                left = size - (at - from);
            }
            rc = left ? mf_replace(fs, mf_sub_tree(s), key, item, left) : mf_delete(fs, mf_sub_tree(s), key);
            break;
        }
    }
    mf_free(item);
    return rc;
}

int mf_readdir(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, uint64_t pos, mf_dirent_t* out) {
    while (pos <= MF_OFFSET_MASK) {
        mf_path_t p;
        int rc = mf_seek(fs, mf_sub_tree(s), mf_key(dir, MF_T_NAME, pos & ~SLOT_MASK), &p);
        if (rc <= 0) return rc;
        mf_key_t key = mf_item(&p)->key;
        if (key.obj != dir || mf_key_type(&key) != MF_T_NAME) {
            mf_release(fs, &p);
            return 0;
        }
        const uint64_t base = mf_key_off(&key);
        const uint64_t first = base == (pos & ~SLOT_MASK) ? pos & SLOT_MASK : 0;
        uint64_t best = MF_NAME_SLOTS;
        mf_name_t e;
        const char* n;
        for (uint32_t at = 0; next_name(mf_item_data(&p), mf_item(&p)->len, &at, &e, &n);) {
            if (e.slot < first || e.slot >= best) continue;
            best = e.slot;
            out->ino = e.ino;
            out->type = e.type;
            out->len = e.len;
            memcpy(out->name, n, e.len);
            out->name[e.len] = '\0';
        }
        mf_release(fs, &p);
        if (best < MF_NAME_SLOTS) {
            out->next = base + best + 1;
            return 1;
        }
        pos = base + MF_NAME_SLOTS;
    }
    return 0;
}

/* ---- making, linking, removing, renaming ---- */

static int get_dir(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, mf_inode_t* d) {
    int rc = get_inode(fs, s, dir, d);
    return rc != 0 ? rc : !IS(d, DIR) ? -ENOTDIR : d->links == 0 ? -ENOENT : 0;
}

static uint8_t type_of(const mf_inode_t* i) { return IS(i, DIR) ? MF_DT_DIR : IS(i, LNK) ? MF_DT_LINK : MF_DT_FILE; }

int mf_create(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint32_t mode, uint32_t uid, uint32_t gid,
              const char* target, uint64_t* ino) {
    mf_inode_t d, i;
    uint64_t there;
    uint32_t len;
    int rc = check_name(name, &len);
    if (rc != 0) return rc == -EINVAL ? -EEXIST : rc;
    const size_t tlen = target ? strlen(target) : 0;
    memset(&i, 0, sizeof(i));
    i.mode = mode;
    if (!IS(&i, REG) && !IS(&i, DIR) && !IS(&i, LNK)) return -EOPNOTSUPP;
    if (IS(&i, LNK) && tlen == 0) return -ENOENT;
    if (tlen > MF_INLINE_MAX) return -ENAMETOOLONG;
    rc = mf_begin(fs, s, 1, 0);
    if (rc != 0) return rc;
    rc = get_dir(fs, s, dir, &d);
    if (rc == 0) {
        rc = mf_lookup(fs, s, dir, name, &there, 0);
        rc = rc == 0 ? -EEXIST : rc == -ENOENT ? room_for_name(fs, s, dir, name) : rc;
    }
    if (rc != 0) return mf_end(fs, rc);
    const uint64_t me = s->item.next_ino++;
    i.uid = uid;
    i.gid = gid;
    i.links = IS(&i, DIR) ? 2 : 1;
    i.size = tlen;
    i.parent = IS(&i, DIR) ? dir : 0;
    i.atime = i.mtime = i.ctime = i.btime = d.mtime = d.ctime = now(fs);
    d.size++;
    if (IS(&i, DIR)) d.links++;
    rc = put_inode(fs, s, me, &i);
    if (rc == 0 && tlen) rc = mf_insert(fs, mf_sub_tree(s), mf_key(me, MF_T_TARGET, 0), target, (uint32_t)tlen);
    if (rc == 0) rc = add_name(fs, s, dir, name, me, type_of(&i));
    if (rc == 0) rc = put_inode(fs, s, dir, &d);
    *ino = me;
    return mf_end(fs, rc);
}

int mf_link(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t dir, const char* name) {
    mf_inode_t d, i;
    uint64_t there;
    uint32_t len;
    int rc = check_name(name, &len);
    if (rc != 0) return rc == -EINVAL ? -EEXIST : rc;
    rc = mf_begin(fs, s, 1, 0);
    if (rc != 0) return rc;
    rc = get_dir(fs, s, dir, &d);
    if (rc == 0) rc = get_inode(fs, s, ino, &i);
    if (rc == 0) rc = IS(&i, DIR) ? -EPERM : i.links == 0 ? -ENOENT : i.links == ~0U ? -EMLINK : 0;
    if (rc == 0) {
        rc = mf_lookup(fs, s, dir, name, &there, 0);
        rc = rc == 0 ? -EEXIST : rc == -ENOENT ? room_for_name(fs, s, dir, name) : rc;
    }
    if (rc == 0) {
        i.links++;
        d.size++;
        i.ctime = d.mtime = d.ctime = now(fs);
        rc = add_name(fs, s, dir, name, ino, type_of(&i));
        if (rc == 0) rc = put_inode(fs, s, ino, &i);
        if (rc == 0) rc = put_inode(fs, s, dir, &d);
    }
    return mf_end(fs, rc);
}

/* One name less. d is the folder that has it; the caller writes that one. */
static int drop_link(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* i, mf_inode_t* d, uint64_t* gone) {
    int rc = 0;
    if (IS(i, DIR)) {
        i->links = 0;
        d->links--;
    } else {
        i->links--;
    }
    i->ctime = now(fs);
    if (i->links == 0) {
        uint8_t what = 0;
        rc = mf_replace(fs, mf_sub_tree(s), mf_key(MF_OBJ_ORPHANS, MF_T_ORPHAN, ino), &what, 1);
        *gone = ino;
    }
    return rc != 0 ? rc : put_inode(fs, s, ino, i);
}

int mf_unlink(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, int is_rmdir, uint64_t* gone) {
    mf_inode_t d, i;
    uint64_t ino;
    *gone = 0;
    int rc = mf_begin(fs, s, 0, 1);
    if (rc != 0) return rc;
    rc = get_dir(fs, s, dir, &d);
    if (rc == 0) rc = mf_lookup(fs, s, dir, name, &ino, 0);
    if (rc == 0) rc = get_inode(fs, s, ino, &i);
    if (rc == 0) rc = is_rmdir ? !IS(&i, DIR) ? -ENOTDIR : i.size ? -ENOTEMPTY : 0 : IS(&i, DIR) ? -EISDIR : 0;
    if (rc == 0) {
        d.size--;
        d.mtime = d.ctime = now(fs);
        rc = change_name(fs, s, dir, name, 0, 0);
        if (rc == 0) rc = drop_link(fs, s, ino, &i, &d, gone);
        if (rc == 0) rc = put_inode(fs, s, dir, &d);
    }
    return mf_end(fs, rc);
}

/* Is `dir` the folder `ino` or below it? */
static int is_below(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, uint64_t ino) {
    mf_inode_t d;
    for (int depth = 0; depth < 100000; depth++) {
        if (dir == ino) return 1;
        if (dir == MF_ROOT_INO) return 0;
        int rc = get_inode(fs, s, dir, &d);
        if (rc != 0) return rc;
        dir = d.parent;
    }
    return -EIO;
}

int mf_rename(mf_fs_t* fs, mf_sub_t* s, uint64_t dir1, const char* name1, uint64_t dir2, const char* name2, uint64_t* gone) {
    mf_inode_t d1, d2, i, old;
    uint64_t ino, there = 0;
    uint32_t len;
    *gone = 0;
    int rc = check_name(name1, &len);
    if (rc == 0) rc = check_name(name2, &len);
    if (rc != 0) return rc;
    rc = mf_begin(fs, s, 1, 0);
    if (rc != 0) return rc;
    rc = get_dir(fs, s, dir1, &d1);
    if (rc == 0) rc = get_dir(fs, s, dir2, &d2);
    if (rc == 0) rc = mf_lookup(fs, s, dir1, name1, &ino, 0);
    if (rc == 0) rc = get_inode(fs, s, ino, &i);
    if (rc == 0) {
        rc = mf_lookup(fs, s, dir2, name2, &there, 0);
        if (rc == -ENOENT) rc = 0, there = 0;
    }
    if (rc == 0 && there == ino) return mf_end(fs, 0); /* two names of the same file: POSIX says do nothing */
    if (rc == 0 && IS(&i, DIR)) {
        rc = is_below(fs, s, dir2, ino);
        if (rc > 0) rc = -EINVAL;
    }
    if (rc == 0 && there) {
        rc = get_inode(fs, s, there, &old);
        if (rc == 0) rc = IS(&old, DIR) ? !IS(&i, DIR) ? -EISDIR : old.size ? -ENOTEMPTY : 0 : IS(&i, DIR) ? -ENOTDIR : 0;
    } else if (rc == 0) {
        rc = room_for_name(fs, s, dir2, name2);
    }
    if (rc != 0) return mf_end(fs, rc);

    mf_inode_t* to = dir1 == dir2 ? &d1 : &d2; /* only one copy of a folder */
    if (there) rc = change_name(fs, s, dir2, name2, ino, type_of(&i));
    else rc = add_name(fs, s, dir2, name2, ino, type_of(&i));
    if (rc == 0) rc = change_name(fs, s, dir1, name1, 0, 0);
    if (rc == 0 && there) rc = drop_link(fs, s, there, &old, to, gone);
    d1.size--;
    if (!there) to->size++;
    if (IS(&i, DIR) && dir1 != dir2) {
        d1.links--;
        to->links++;
        i.parent = dir2;
    }
    i.ctime = d1.mtime = d1.ctime = to->mtime = to->ctime = now(fs);
    if (rc == 0) rc = put_inode(fs, s, ino, &i);
    if (rc == 0) rc = put_inode(fs, s, dir1, &d1);
    if (rc == 0 && to != &d1) rc = put_inode(fs, s, dir2, &d2);
    return mf_end(fs, rc);
}

int mf_readlink(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, char* buf, uint32_t size) {
    mf_path_t p;
    int rc = mf_search(fs, mf_sub_tree(s), mf_key(ino, MF_T_TARGET, 0), 0, &p);
    if (rc <= 0) {
        if (rc == 0) mf_release(fs, &p);
        return rc ? rc : -EINVAL;
    }
    uint32_t len = mf_item(&p)->len;
    if (len > size) len = size;
    memcpy(buf, mf_item_data(&p), len);
    mf_release(fs, &p);
    return (int)len;
}

/* ---- contents ---- */

typedef struct { mf_extent_t e; uint32_t crc[MF_EXTENT_MAX]; } extent_buf_t;

/* The extent that covers `block` of the file, or else the next one. 1 and its first block in *at, or 0. */
static int find_extent(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t block, uint64_t* at, extent_buf_t* x) {
    mf_path_t p;
    uint64_t from = block;
    for (int turn = 0; turn < 2; turn++) {
        int rc = turn ? mf_seek(fs, mf_sub_tree(s), mf_key(ino, MF_T_EXTENT, block), &p)
                      : mf_seek_back(fs, mf_sub_tree(s), mf_key(ino, MF_T_EXTENT, block), &p);
        if (rc < 0) return rc;
        if (rc == 0) continue;
        mf_key_t key = mf_item(&p)->key;
        const uint32_t len = mf_item(&p)->len;
        rc = 0;
        if (key.obj == ino && mf_key_type(&key) == MF_T_EXTENT) {
            from = mf_key_off(&key);
            if (len < sizeof(x->e) || len > sizeof(*x)) rc = -EIO;
            if (rc == 0) memcpy(x, mf_item_data(&p), len);
            if (rc == 0 && (x->e.count == 0 || x->e.count > MF_EXTENT_MAX || len != sizeof(x->e) + x->e.count * 4 ||
                            x->e.block < MF_FIRST_DATA || x->e.block + x->e.count > fs->super.blocks)) rc = -EIO;
            if (rc == 0 && (turn || from + x->e.count > block)) rc = 1;
        }
        mf_release(fs, &p);
        if (rc != 0) {
            *at = from;
            return rc;
        }
    }
    return 0;
}

static int put_extent(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t at, const extent_buf_t* x) {
    return mf_replace(fs, mf_sub_tree(s), mf_key(ino, MF_T_EXTENT, at), x, (uint32_t)sizeof(x->e) + x->e.count * 4);
}

/* Give back the blocks from..to of a file, at most `max` extents of them. 1: there are more. */
static int punch(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* i, uint64_t from, uint64_t to, uint32_t max) {
    extent_buf_t x, part;
    uint64_t at;
    while (from < to) {
        int rc = find_extent(fs, s, ino, from, &at, &x);
        if (rc < 0) return rc;
        if (rc == 0 || at >= to) return 0;
        if (max-- == 0) return 1;
        const uint64_t end = at + x.e.count, a = at > from ? at : from, b = end < to ? end : to;
        /* If a snapshot shares this leaf, the blocks have one user: the leaf. Copying it gives them their second. */
        mf_path_t p;
        rc = mf_search(fs, mf_sub_tree(s), mf_key(ino, MF_T_EXTENT, at), 1, &p);
        if (rc < 0) return rc;
        mf_release(fs, &p);
        for (uint64_t k = a; k < b; k++) {
            rc = mf_ref_drop(fs, x.e.block + (k - at));
            if (rc < 0) return rc;
        }
        i->blocks -= b - a;
        s->item.used -= b - a;
        if (x.e.gen >= s->item.made) s->item.fresh -= b - a;
        s->dirty = 1;
        if (a == at) {
            rc = mf_delete(fs, mf_sub_tree(s), mf_key(ino, MF_T_EXTENT, at));
        } else {
            part = x;
            part.e.count = (uint32_t)(a - at);
            rc = put_extent(fs, s, ino, at, &part);
        }
        if (rc == 0 && b < end) {
            part.e = x.e;
            part.e.block += b - at;
            part.e.count = (uint32_t)(end - b);
            memcpy(part.crc, x.crc + (b - at), part.e.count * 4);
            rc = put_extent(fs, s, ino, b, &part);
        }
        if (rc != 0) return rc;
        from = b;
    }
    return 0;
}

/* Put whole blocks into the file, in place of what was there. The data goes to the disk at once, to free
 * blocks; it counts from the next commit on. */
static int store(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* i, uint64_t at, uint32_t count, const uint8_t* data) {
    extent_buf_t x, before;
    while (count > 0) {
        uint64_t block, was;
        uint32_t got;
        int rc;
        if (fs->test_flags & MF_BUG_IN_PLACE) { /* a bug on purpose: overwrite */
            rc = find_extent(fs, s, ino, at, &was, &x);
            if (rc == 1 && was <= at) {
                fs->changed = 1;
                x.crc[at - was] = mf_crc(data, MF_BLOCK);
                rc = fs->dev.write(fs->dev.ctx, x.e.block + (at - was), 1, data);
                if (rc == 0) rc = put_extent(fs, s, ino, was, &x);
                if (rc != 0) return rc;
                at++, count--, data += MF_BLOCK;
                continue;
            }
        }
        rc = mf_alloc(fs, count < MF_EXTENT_MAX ? count : MF_EXTENT_MAX, &block, &got);
        if (rc == 0) rc = fs->dev.write(fs->dev.ctx, block, got, data);
        if (rc == 0) rc = punch(fs, s, ino, i, at, at + got, ~0U);
        if (rc != 0) return rc;
        x.e.block = block;
        x.e.gen = fs->super.gen;
        x.e.count = got;
        x.e.pad = 0;
        for (uint32_t k = 0; k < got; k++) x.crc[k] = mf_crc(data + (size_t)k * MF_BLOCK, MF_BLOCK);
        uint64_t key = at;
        if (at > 0) { /* does it go on where the one before ends? */
            rc = find_extent(fs, s, ino, at - 1, &was, &before);
            if (rc < 0) return rc;
            if (rc == 1 && was < at && before.e.block + before.e.count == block && before.e.gen == x.e.gen &&
                before.e.count + got <= MF_EXTENT_MAX) {
                memcpy(before.crc + before.e.count, x.crc, got * 4);
                before.e.count += got;
                x = before;
                key = was;
            }
        }
        rc = put_extent(fs, s, ino, key, &x);
        if (rc != 0) return rc;
        i->blocks += got;
        s->item.used += got;
        s->item.fresh += got;
        s->dirty = 1;
        at += got;
        count -= got;
        data += (size_t)got * MF_BLOCK;
    }
    return 0;
}

static int check_data(mf_fs_t* fs, uint64_t ino, uint64_t block, const void* data, uint32_t crc) {
    if (mf_crc(data, MF_BLOCK) == crc || (fs->test_flags & MF_BUG_NO_CRC)) return 0;
    fs->bad_blocks++;
    mf_log("myfs: wrong checksum in block %llu (contents of inode %llu)\n", (unsigned long long)block, (unsigned long long)ino);
    return -EIO;
}

/* Whole blocks of a file; holes give zeros. tmp is not needed: buf has room for all of them. */
static int load(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t at, uint32_t count, uint8_t* buf) {
    extent_buf_t x;
    while (count > 0) {
        uint64_t from;
        int rc = find_extent(fs, s, ino, at, &from, &x);
        if (rc < 0) return rc;
        uint32_t n = rc == 0 || from >= at + count ? count : from > at ? (uint32_t)(from - at) : 0;
        if (n) {
            memset(buf, 0, (size_t)n * MF_BLOCK);
        } else {
            const uint32_t skip = (uint32_t)(at - from);
            n = x.e.count - skip < count ? x.e.count - skip : count;
            rc = fs->dev.read(fs->dev.ctx, x.e.block + skip, n, buf);
            for (uint32_t k = 0; k < n && rc == 0; k++) rc = check_data(fs, ino, x.e.block + skip + k, buf + (size_t)k * MF_BLOCK, x.crc[skip + k]);
            if (rc != 0) return rc;
        }
        at += n;
        count -= n;
        buf += (size_t)n * MF_BLOCK;
    }
    return 0;
}

static int load_inline(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const mf_inode_t* i, uint8_t* buf) {
    int rc = get_item(fs, s, mf_key(ino, MF_T_INLINE, 0), buf, MF_INLINE_MAX);
    return rc < 0 ? (rc == -ENOENT ? -EIO : rc) : (uint64_t)rc == i->size ? 0 : -EIO;
}

int64_t mf_read(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t off, void* buf, uint32_t len) {
    mf_inode_t i;
    int rc = get_inode(fs, s, ino, &i);
    if (rc != 0) return rc;
    if (IS(&i, DIR)) return -EISDIR;
    if (!IS(&i, REG)) return -EINVAL;
    if (off >= i.size) return 0;
    if (len > i.size - off) len = (uint32_t)(i.size - off);
    if (len > 0x7FFFF000U) len = 0x7FFFF000U;
    uint8_t *tmp = mf_malloc(MF_BLOCK), *out = buf;
    if (!tmp) return -ENOMEM;
    uint32_t done = 0;
    if (i.flags & MF_INO_INLINE) {
        rc = load_inline(fs, s, ino, &i, tmp);
        if (rc == 0) memcpy(out, tmp + off, len);
        if (rc == 0) done = len;
    }
    while (rc == 0 && done < len) {
        const uint64_t at = (off + done) / MF_BLOCK;
        const uint32_t skip = (uint32_t)((off + done) % MF_BLOCK);
        uint32_t n = (len - done) / MF_BLOCK;
        if (skip == 0 && n > 0) {
            if (n > MF_EXTENT_MAX) n = MF_EXTENT_MAX;
            rc = load(fs, s, ino, at, n, out + done);
            n *= MF_BLOCK;
            if (rc != 0 && n > MF_BLOCK) { /* what is in front of the bad block can still be read */
                n = MF_BLOCK;
                rc = load(fs, s, ino, at, 1, out + done);
            }
        } else {
            n = MF_BLOCK - skip < len - done ? MF_BLOCK - skip : len - done;
            rc = load(fs, s, ino, at, 1, tmp);
            if (rc == 0) memcpy(out + done, tmp + skip, n);
        }
        if (rc == 0) done += n;
    }
    mf_free(tmp);
    return done ? (int64_t)done : rc;
}

/* Free what is behind the end after a truncate. The inode says that this is not finished yet. */
static int finish_cut(mf_fs_t* fs, mf_sub_t* s, uint64_t ino) {
    for (;;) {
        mf_inode_t i;
        int rc = mf_begin(fs, s, 0, 1);
        if (rc != 0) return rc;
        rc = get_inode(fs, s, ino, &i);
        if (rc != 0 || !(i.flags & MF_INO_CUT)) return mf_end(fs, rc);
        rc = punch(fs, s, ino, &i, (i.size + MF_BLOCK - 1) / MF_BLOCK, MF_OFFSET_MASK, 16);
        const int more = rc == 1;
        if (rc == 0) {
            i.flags &= ~MF_INO_CUT;
            rc = mf_delete(fs, mf_sub_tree(s), mf_key(MF_OBJ_ORPHANS, MF_T_ORPHAN, ino));
        }
        if (rc >= 0) rc = put_inode(fs, s, ino, &i);
        rc = mf_end(fs, rc);
        if (rc != 0 || !more) return rc;
    }
}

/* The contents of a small file move into a block, because it grows */
static int leave_inline(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* i, uint8_t* tmp) {
    memset(tmp, 0, MF_BLOCK);
    int rc = load_inline(fs, s, ino, i, tmp);
    if (rc == 0) rc = mf_delete(fs, mf_sub_tree(s), mf_key(ino, MF_T_INLINE, 0));
    i->flags &= ~MF_INO_INLINE;
    return rc != 0 ? rc : store(fs, s, ino, i, 0, 1, tmp);
}

/* At most MF_EXTENT_MAX blocks, in one operation */
static int64_t write_some(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t off, const uint8_t* buf, uint32_t len) {
    mf_inode_t i;
    const uint32_t head = (uint32_t)(off % MF_BLOCK);
    if (len > MF_EXTENT_MAX * MF_BLOCK - head) len = MF_EXTENT_MAX * MF_BLOCK - head;
    uint8_t* tmp = mf_malloc(MF_BLOCK);
    if (!tmp) return -ENOMEM;
    int rc = mf_begin(fs, s, (head + len + MF_BLOCK - 1) / MF_BLOCK + 1, 0);
    if (rc != 0) {
        mf_free(tmp);
        return rc;
    }
    rc = get_inode(fs, s, ino, &i);
    if (rc != 0) goto out;
    const uint64_t end = off + len > i.size ? off + len : i.size;
    if (end <= MF_INLINE_MAX && ((i.flags & MF_INO_INLINE) || (i.size == 0 && i.blocks == 0))) {
        memset(tmp, 0, MF_BLOCK);
        if (i.flags & MF_INO_INLINE) rc = load_inline(fs, s, ino, &i, tmp);
        memcpy(tmp + off, buf, len);
        if (rc == 0) rc = mf_replace(fs, mf_sub_tree(s), mf_key(ino, MF_T_INLINE, 0), tmp, (uint32_t)end);
        i.flags |= MF_INO_INLINE;
    } else {
        /* Reading the old edges can fail, so it comes before all changes */
        const uint64_t first = off / MF_BLOCK, last = (off + len - 1) / MF_BLOCK;
        uint8_t* edge = 0;
        uint32_t done = 0;
        const uint32_t tail = (uint32_t)((off + len) % MF_BLOCK);
        const int was_inline = (i.flags & MF_INO_INLINE) != 0;
        if (!was_inline && tail && last > first) {
            edge = mf_malloc(MF_BLOCK);
            rc = edge ? load(fs, s, ino, last, 1, edge) : -ENOMEM;
        }
        if (rc == 0 && was_inline) rc = leave_inline(fs, s, ino, &i, tmp);
        if (rc == 0 && (head || len < MF_BLOCK)) {
            const uint32_t n = len < MF_BLOCK - head ? len : MF_BLOCK - head;
            rc = load(fs, s, ino, first, 1, tmp);
            if (rc == 0) {
                memcpy(tmp + head, buf, n);
                rc = store(fs, s, ino, &i, first, 1, tmp);
            }
            done = n;
        }
        const uint32_t whole = (len - done) / MF_BLOCK;
        if (rc == 0 && whole) rc = store(fs, s, ino, &i, (off + done) / MF_BLOCK, whole, buf + done);
        done += whole * MF_BLOCK;
        if (rc == 0 && done < len) {
            if (edge) memcpy(tmp, edge, MF_BLOCK);
            else memset(tmp, 0, MF_BLOCK); /* it was inline: one block, which is not this one */
            memcpy(tmp, buf + done, len - done);
            rc = store(fs, s, ino, &i, last, 1, tmp);
        }
        mf_free(edge);
    }
    i.size = end;
    i.mtime = i.ctime = now(fs);
    if (rc == 0) rc = put_inode(fs, s, ino, &i);
out:
    mf_free(tmp);
    rc = mf_end(fs, rc);
    return rc != 0 ? rc : (int64_t)len;
}

/* May the contents be changed? Also finishes a truncate that was interrupted. */
static int open_contents(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* i) {
    int rc = get_inode(fs, s, ino, i);
    if (rc != 0) return rc;
    if (IS(i, DIR)) return -EISDIR;
    if (!IS(i, REG)) return -EINVAL;
    if (!(i->flags & MF_INO_CUT)) return 0;
    rc = finish_cut(fs, s, ino);
    return rc != 0 ? rc : get_inode(fs, s, ino, i);
}

int64_t mf_write(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t off, const void* buf, uint32_t len) {
    mf_inode_t i;
    int rc = open_contents(fs, s, ino, &i);
    if (rc != 0) return rc;
    if (len == 0) return 0;
    if (off >= MF_MAX_SIZE) return -EFBIG;
    if (len > MF_MAX_SIZE - off) len = (uint32_t)(MF_MAX_SIZE - off);
    if (len > 0x7FFFF000U) len = 0x7FFFF000U;
    uint32_t done = 0;
    while (done < len) {
        int64_t n = write_some(fs, s, ino, off + done, (const uint8_t*)buf + done, len - done);
        if (n < 0) return done ? (int64_t)done : n;
        done += (uint32_t)n;
    }
    return done;
}

int mf_truncate(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t size) {
    mf_inode_t i;
    if (size > MF_MAX_SIZE) return -EFBIG;
    int rc = open_contents(fs, s, ino, &i);
    if (rc != 0) return rc;
    uint8_t* tmp = mf_malloc(MF_BLOCK);
    if (!tmp) return -ENOMEM;
    const int shorter = size < i.size;
    rc = mf_begin(fs, s, 2, shorter);
    if (rc != 0) {
        mf_free(tmp);
        return rc;
    }
    const uint32_t tail = (uint32_t)(size % MF_BLOCK);
    if (i.flags & MF_INO_INLINE) {
        const mf_key_t key = mf_key(ino, MF_T_INLINE, 0);
        if (size > MF_INLINE_MAX) {
            rc = leave_inline(fs, s, ino, &i, tmp);
        } else {
            memset(tmp, 0, MF_BLOCK);
            rc = load_inline(fs, s, ino, &i, tmp);
            if (rc == 0) rc = size ? mf_replace(fs, mf_sub_tree(s), key, tmp, (uint32_t)size) : mf_delete(fs, mf_sub_tree(s), key);
            if (size == 0) i.flags &= ~MF_INO_INLINE;
        }
    } else if (shorter && i.blocks) {
        /* The rest of the last block must be zeros, in case the file grows again */
        if (tail) {
            extent_buf_t x;
            uint64_t at;
            rc = find_extent(fs, s, ino, size / MF_BLOCK, &at, &x);
            if (rc == 1 && at <= size / MF_BLOCK) {
                rc = load(fs, s, ino, size / MF_BLOCK, 1, tmp);
                memset(tmp + tail, 0, MF_BLOCK - tail);
                if (rc == 0) rc = store(fs, s, ino, &i, size / MF_BLOCK, 1, tmp);
            } else if (rc > 0) {
                rc = 0;
            }
        }
        uint8_t what = 1;
        i.flags |= MF_INO_CUT;
        if (rc == 0) rc = mf_replace(fs, mf_sub_tree(s), mf_key(MF_OBJ_ORPHANS, MF_T_ORPHAN, ino), &what, 1);
    }
    i.size = size;
    i.mtime = i.ctime = now(fs);
    if (rc == 0) rc = put_inode(fs, s, ino, &i);
    mf_free(tmp);
    rc = mf_end(fs, rc);
    return rc != 0 || !(i.flags & MF_INO_CUT) ? rc : finish_cut(fs, s, ino);
}

/* ---- the end of a file ---- */

int mf_evict(mf_fs_t* fs, mf_sub_t* s, uint64_t ino) {
    for (;;) {
        mf_inode_t i;
        int rc = mf_begin(fs, s, 0, 1);
        if (rc != 0) return rc;
        rc = get_inode(fs, s, ino, &i);
        if (rc == 0 && i.links) rc = -EBUSY;
        if (rc != 0) return mf_end(fs, rc);
        rc = punch(fs, s, ino, &i, 0, MF_OFFSET_MASK, 16);
        int more = rc == 1;
        for (int n = 0; rc == 0 && n < 16; n++) { /* attributes, link target, small contents */
            mf_path_t p;
            rc = mf_seek(fs, mf_sub_tree(s), mf_key(ino, MF_T_INODE, 1), &p);
            if (rc <= 0) break;
            const mf_key_t key = mf_item(&p)->key;
            mf_release(fs, &p);
            rc = 0;
            if (key.obj != ino) break;
            rc = mf_delete(fs, mf_sub_tree(s), key);
            more = n == 15;
        }
        if (rc >= 0) rc = more ? put_inode(fs, s, ino, &i) : mf_delete(fs, mf_sub_tree(s), mf_key(ino, MF_T_INODE, 0));
        if (rc == 0 && !more) rc = mf_delete(fs, mf_sub_tree(s), mf_key(MF_OBJ_ORPHANS, MF_T_ORPHAN, ino));
        rc = mf_end(fs, rc);
        if (rc != 0 || !more) return rc;
    }
}

int mf_orphans(mf_fs_t* fs, mf_sub_t* s) {
    if (fs->read_only || (s->item.flags & MF_SUB_READONLY)) return 0;
    for (;;) {
        mf_path_t p;
        int rc = mf_seek(fs, mf_sub_tree(s), mf_key(MF_OBJ_ORPHANS, MF_T_ORPHAN, 0), &p);
        if (rc <= 0) return rc;
        const mf_key_t key = mf_item(&p)->key;
        const int cut = mf_item(&p)->len == 1 && *(const uint8_t*)mf_item_data(&p) == 1;
        mf_release(fs, &p);
        if (key.obj != MF_OBJ_ORPHANS) return 0;
        const uint64_t ino = mf_key_off(&key);
        rc = cut ? finish_cut(fs, s, ino) : mf_evict(fs, s, ino);
        if (rc != 0) return rc;
    }
}

/* ---- attributes ---- */

static int next_attr(const uint8_t* item, uint32_t len, uint32_t* at, mf_xattr_t* e, const char** name) {
    if (*at + sizeof(*e) > len) return 0;
    memcpy(e, item + *at, sizeof(*e));
    if (e->name_len == 0 || *at + sizeof(*e) + e->name_len + e->value_len > len) return 0;
    *name = (const char*)item + *at + sizeof(*e);
    *at += (uint32_t)sizeof(*e) + e->name_len + e->value_len;
    return 1;
}

int mf_getxattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name, void* buf, uint32_t size) {
    const size_t len = strlen(name);
    if (len == 0 || len > MF_NAME_MAX) return -ERANGE;
    mf_path_t p;
    int rc = mf_search(fs, mf_sub_tree(s), mf_key(ino, MF_T_XATTR, mf_hash_name(fs, name, (uint32_t)len)), 0, &p);
    if (rc < 0) return rc;
    int found = -ENODATA;
    if (rc == 1) {
        mf_xattr_t e;
        const char* n;
        for (uint32_t at = 0; next_attr(mf_item_data(&p), mf_item(&p)->len, &at, &e, &n);) {
            if (e.name_len != len || memcmp(n, name, len) != 0) continue;
            found = size == 0 ? e.value_len : e.value_len > size ? -ERANGE : e.value_len;
            if (size && found > 0) memcpy(buf, n + len, e.value_len);
            break;
        }
    }
    mf_release(fs, &p);
    return found;
}

/* value 0: remove it */
static int set_attr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name, const void* value, uint32_t vlen) {
    const uint32_t len = (uint32_t)strlen(name);
    mf_inode_t i;
    if (len == 0 || len > MF_NAME_MAX) return -ERANGE;
    if (vlen > MF_INLINE_MAX) return -E2BIG;
    if (sizeof(mf_xattr_t) + len + vlen > MF_ITEM_MAX) return -ENOSPC;
    uint8_t* item = mf_malloc(MF_ITEM_MAX);
    if (!item) return -ENOMEM;
    int rc = mf_begin(fs, s, 0, value == 0);
    if (rc != 0) {
        mf_free(item);
        return rc;
    }
    const mf_key_t key = mf_key(ino, MF_T_XATTR, mf_hash_name(fs, name, len));
    rc = get_inode(fs, s, ino, &i);
    if (rc == 0) rc = get_item(fs, s, key, item, MF_ITEM_MAX);
    if (rc == -ENOENT && i.mode) rc = 0;
    if (rc >= 0) {
        uint32_t size = (uint32_t)rc, at = 0, from = 0;
        int had = 0;
        mf_xattr_t e;
        const char* n;
        rc = 0;
        for (; next_attr(item, size, &at, &e, &n); from = at) {
            if (e.name_len != len || memcmp(n, name, len) != 0) continue;
            memmove(item + from, item + at, size - at);
            size -= at - from;
            had = 1;
            break;
        }
        if (!value && !had) rc = -ENODATA;
        if (value && size + sizeof(e) + len + vlen > MF_ITEM_MAX) rc = -ENOSPC;
        if (rc == 0 && value) {
            e.name_len = (uint8_t)len;
            e.value_len = (uint16_t)vlen;
            memcpy(item + size, &e, sizeof(e));
            memcpy(item + size + sizeof(e), name, len);
            memcpy(item + size + sizeof(e) + len, value, vlen);
            size += (uint32_t)sizeof(e) + len + vlen;
        }
        i.ctime = now(fs);
        if (rc == 0) rc = size ? mf_replace(fs, mf_sub_tree(s), key, item, size) : mf_delete(fs, mf_sub_tree(s), key);
        if (rc == 0) rc = put_inode(fs, s, ino, &i);
    }
    mf_free(item);
    return mf_end(fs, rc);
}

int mf_setxattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name, const void* value, uint32_t len) {
    return set_attr(fs, s, ino, name, value ? value : "", value ? len : 0);
}

int mf_removexattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name) { return set_attr(fs, s, ino, name, 0, 0); }

int mf_listxattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t* pos, char name[MF_NAME_MAX + 1]) {
    while (*pos <= MF_OFFSET_MASK) {
        mf_path_t p;
        int rc = mf_seek(fs, mf_sub_tree(s), mf_key(ino, MF_T_XATTR, *pos & ~SLOT_MASK), &p);
        if (rc <= 0) return rc;
        const mf_key_t key = mf_item(&p)->key;
        if (key.obj != ino || mf_key_type(&key) != MF_T_XATTR) {
            mf_release(fs, &p);
            return 0;
        }
        const uint64_t base = mf_key_off(&key), want = base == (*pos & ~SLOT_MASK) ? *pos & SLOT_MASK : 0;
        uint64_t k = 0;
        int found = 0;
        mf_xattr_t e;
        const char* n;
        for (uint32_t at = 0; !found && next_attr(mf_item_data(&p), mf_item(&p)->len, &at, &e, &n); k++) {
            if (k != want) continue;
            memcpy(name, n, e.name_len);
            name[e.name_len] = '\0';
            found = 1;
        }
        mf_release(fs, &p);
        *pos = found && want + 1 < MF_NAME_SLOTS ? base + want + 1 : base + MF_NAME_SLOTS;
        if (found) return 1;
    }
    return 0;
}
