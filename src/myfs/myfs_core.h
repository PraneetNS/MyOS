#ifndef MYFS_CORE_H
#define MYFS_CORE_H

/*
 * The part of MyFS that is the same in the kernel, in mkfs, fsck and in the tests: trees,
 * space, commits, files. No locks: the caller makes sure that only one call runs at a time.
 * All functions return 0 or more, or a negative errno.
 *
 *   myfs_tree.c   nodes, the cache of nodes, trees
 *   myfs_space.c  reference table, finding free blocks
 *   myfs_commit.c mount, mkfs, commit, snapshots
 *   myfs_file.c   files, folders, attributes
 *   myfs_check.c  is the structure consistent?
 *   myfs_scrub.c  read everything while it is in use; tell the disk what is free
 */

#include <stddef.h>
#include <stdint.h>
#include "myfs_format.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- what the surroundings provide ---- */

void* mf_malloc(size_t size);
void mf_free(void* p);
void mf_log(const char* format, ...) __attribute__((format(printf, 1, 2)));

typedef struct {
    void* ctx;
    uint64_t blocks;
    int (*read)(void* ctx, uint64_t block, uint32_t count, void* buf);
    int (*write)(void* ctx, uint64_t block, uint32_t count, const void* buf);
    int (*flush)(void* ctx);
    mf_time_t (*now)(void* ctx);
    int (*discard)(void* ctx, uint64_t block, uint32_t count); /* optional: nobody needs these any more */
} mf_dev_t;

/* ---- state ---- */

typedef struct mf_buf {     /* a block in memory */
    struct mf_buf *hash_next, *prev, *next;
    uint64_t block;         /* reference table, changed: 0 until the commit gives it a place */
    uint64_t gen;           /* of the pointer it was read through */
    uint64_t index;         /* reference table */
    uint32_t pins;
    uint8_t level, dirty;
    union { uint8_t* data; mf_node_t* node; mf_refs_t* refs; };
} mf_buf_t;

#define MF_HASH 1024U

typedef struct mf_sub {     /* a subvolume in use */
    struct mf_sub* next;
    uint64_t id;
    int dirty;
    mf_subvol_item_t item;
} mf_sub_t;

typedef struct {            /* a tree: of a subvolume, or the root tree (sub = 0) */
    mf_ptr_t* root;
    uint8_t* level;
    mf_sub_t* sub;
} mf_tree_t;

typedef struct mf_fs {
    mf_dev_t dev;
    int read_only;
    int broken;             /* a change could not be finished: nothing is written any more */
    int changed;            /* the running operation has changed something */
    int committing;
    /* For a caller that keeps data in memory: blocks that it will still write, and the function that writes all of
     * them. It runs before each commit, so that no commit has only a part of what was done until then. */
    uint64_t promised;
    int (*write_back)(struct mf_fs* fs);
    int writing_back;
    mf_super_t super;       /* the state being made; gen is that of the next commit */
    mf_super_t old[2];      /* the last two on the disk; gen 0: there is none */
    uint32_t reserve;
    uint64_t pinned_now;    /* free now, but used by old[0] */
    uint64_t pinned_old;    /* free now and in old[0], but used by old[1] */
    uint64_t hint;          /* where to look for space */
    mf_buf_t* hash[MF_HASH];        /* by block */
    mf_buf_t* refs_hash[MF_HASH];   /* changed parts of the reference table, by level and index */
    mf_buf_t lru;                   /* clean ones, oldest first */
    mf_buf_t dirty;                 /* changed nodes */
    mf_buf_t dirty_refs;            /* changed parts of the reference table, oldest first */
    uint32_t clean_count, dirty_count, dirty_refs_count;
    uint32_t clean_max, dirty_max;
    mf_sub_t* subs;
    uint64_t bad_blocks;            /* checksum errors since the mount */
    void (*on_commit)(struct mf_fs* fs, uint64_t gen, int done); /* for tests */
    void* user;
    uint32_t test_flags;            /* deliberate bugs, for the tests of the tests */
} mf_fs_t;

#define MF_BUG_NO_CRC       1U
#define MF_BUG_NO_FLUSH     2U
#define MF_BUG_IN_PLACE     4U
#define MF_BUG_EARLY_REUSE  8U
#define MF_BUG_TRIM         16U

/* ---- commit.c ---- */

typedef struct { uint8_t uuid[16], hash_key[16]; const char* label; } mf_mkfs_t;
int mf_mkfs(const mf_dev_t* dev, const mf_mkfs_t* how);
#define MF_MOUNT_RO         1U
#define MF_MOUNT_ROLLBACK   2U      /* take the state before the last one */
int mf_mount(const mf_dev_t* dev, uint32_t flags, mf_fs_t** out);
/* Without a commit: what was not committed is lost */
void mf_unmount(mf_fs_t* fs);
int mf_commit(mf_fs_t* fs);

/* Commits until what was freed can be used: at most twice */
int mf_settle(mf_fs_t* fs);

int mf_sub_get(mf_fs_t* fs, uint64_t id, mf_sub_t** out);
int mf_sub_find(mf_fs_t* fs, const char* name, uint64_t* id);
/* The next subvolume with an id above `after`. -ENOENT: none */
int mf_sub_next(mf_fs_t* fs, uint64_t after, uint64_t* id, mf_subvol_item_t* item);
int mf_snapshot(mf_fs_t* fs, uint64_t from, const char* name, uint32_t flags, uint64_t* id);
/* Mark it, then call mf_sub_reap until it returns 0. Both are safe at a crash. */
int mf_sub_delete(mf_fs_t* fs, uint64_t id);
int mf_sub_reap(mf_fs_t* fs, uint32_t steps);   /* 1: there is more to do */
int mf_sub_set_quota(mf_fs_t* fs, uint64_t id, uint64_t used, uint64_t fresh);

/* ---- file.c ---- */

typedef struct {
    uint64_t ino;
    uint64_t next;          /* position of the next entry */
    uint8_t type;
    uint8_t len;
    char name[MF_NAME_MAX + 1];
} mf_dirent_t;

#define MF_SET_MODE 1U
#define MF_SET_UID  2U
#define MF_SET_GID  4U
#define MF_SET_ATIME 8U
#define MF_SET_MTIME 16U

int mf_getattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, mf_inode_t* out);
int mf_setattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const mf_inode_t* from, uint32_t what);
int mf_lookup(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint64_t* ino, uint8_t* type);
/* The kind is in the mode: a file, a folder, or a link to target */
int mf_create(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint32_t mode, uint32_t uid, uint32_t gid,
              const char* target, uint64_t* ino);
int mf_link(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t dir, const char* name);
/* *gone is the inode if this was its last name. Call mf_evict when nobody has it open. */
int mf_unlink(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, int is_rmdir, uint64_t* gone);
int mf_rename(mf_fs_t* fs, mf_sub_t* s, uint64_t dir1, const char* name1, uint64_t dir2, const char* name2, uint64_t* gone);
int mf_evict(mf_fs_t* fs, mf_sub_t* s, uint64_t ino);
int mf_orphans(mf_fs_t* fs, mf_sub_t* s);       /* after a mount: evict all */
/* pos 0 is the start. 1, or 0 at the end. "." and ".." are not listed. */
int mf_readdir(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, uint64_t pos, mf_dirent_t* out);
int mf_readlink(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, char* buf, uint32_t size);
int64_t mf_read(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t off, void* buf, uint32_t len);
int64_t mf_write(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t off, const void* buf, uint32_t len);
int mf_truncate(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t size);
int mf_getxattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name, void* buf, uint32_t size);
int mf_setxattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name, const void* value, uint32_t len);
int mf_removexattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const char* name);
/* pos as in readdir; the name with a 0 */
int mf_listxattr(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, uint64_t* pos, char name[MF_NAME_MAX + 1]);

/* ---- check.c ---- */

/* Read everything on the disk through a fresh mount, data too if asked. Returns the number of problems, each is logged. */
int mf_check(mf_fs_t* fs, int with_data);
/* Compute again what the trees imply: the reference table, numbers of links and blocks, the list of deleted files.
 * fs must be mounted with MF_MOUNT_RO and is changed. Returns the number of repairs, or -EIO if a part of a tree is
 * lost; then nothing was written. Unmount it afterwards. */
int mf_repair(mf_fs_t* fs);

/* ---- scrub.c ---- */

typedef struct { uint64_t part, sub, index; mf_key_t key; uint64_t blocks, bad; } mf_scrub_t;
/* Start with zeros. Reads about `blocks` blocks of the last commit. 1: call it again, 0: that was all */
int mf_scrub(mf_fs_t* fs, mf_scrub_t* s, uint32_t blocks);
/* Discards the free blocks in `parts` parts of 1020 blocks from *part on. 1: there are more */
int mf_trim(mf_fs_t* fs, uint64_t* part, uint32_t parts, uint64_t* blocks);

/* ---- between the files ---- */

uint32_t mf_crc(const void* data, uint32_t len);
uint64_t mf_hash_name(const mf_fs_t* fs, const char* name, uint32_t len);

/* tree.c */
typedef struct { mf_buf_t* n[MF_LEVELS]; int slot[MF_LEVELS]; int levels; } mf_path_t;
int mf_buf_new(mf_fs_t* fs, mf_buf_t** out);
void mf_buf_put(mf_fs_t* fs, mf_buf_t* b);
void mf_buf_forget(mf_fs_t* fs, uint64_t block);
void mf_drop_all(mf_fs_t* fs);
void mf_list_add(mf_buf_t* head, mf_buf_t* b);
void mf_list_del(mf_buf_t* b);
int mf_read_refs(mf_fs_t* fs, const mf_ptr_t* p, int level, uint64_t index, mf_buf_t** out);
int mf_read_node(mf_fs_t* fs, const mf_ptr_t* p, int level, mf_buf_t** out);
int mf_node_ok(const mf_fs_t* fs, const mf_buf_t* b, const mf_ptr_t* p, int level);
void mf_make_clean(mf_fs_t* fs, mf_buf_t* b);
/* 1: found. 0: not, the path shows where it would be. With cow, all nodes on the path may be changed. */
int mf_search(mf_fs_t* fs, mf_tree_t t, mf_key_t key, int cow, mf_path_t* p);
void mf_release(mf_fs_t* fs, mf_path_t* p);
int mf_next_leaf(mf_fs_t* fs, mf_path_t* p);    /* 1, or 0 at the end; not after a search with cow */
/* The first item with a key of at least `key`: 1 and a path, or 0 */
int mf_seek(mf_fs_t* fs, mf_tree_t t, mf_key_t key, mf_path_t* p);
/* The last item with a key of at most `key` */
int mf_seek_back(mf_fs_t* fs, mf_tree_t t, mf_key_t key, mf_path_t* p);
mf_item_t* mf_item(const mf_path_t* p);
void* mf_item_data(const mf_path_t* p);
/* data may be 0: zeros. *at, if asked for, is where the contents are; valid until the next call */
int mf_insert(mf_fs_t* fs, mf_tree_t t, mf_key_t key, const void* data, uint32_t len);
int mf_delete(mf_fs_t* fs, mf_tree_t t, mf_key_t key);
int mf_replace(mf_fs_t* fs, mf_tree_t t, mf_key_t key, const void* data, uint32_t len); /* insert or change */
int mf_new_root(mf_fs_t* fs, mf_tree_t t);      /* an empty leaf */
int mf_trim_tree(mf_fs_t* fs, mf_tree_t t, uint32_t* steps); /* 1: more to do, 0: the tree is gone */
static inline mf_key_t mf_key(uint64_t obj, int type, uint64_t off) {
    mf_key_t k = { obj, ((uint64_t)type << 56) | (off & MF_OFFSET_MASK) };
    return k;
}
static inline int mf_key_type(const mf_key_t* k) { return (int)(k->off >> 56); }
static inline uint64_t mf_key_off(const mf_key_t* k) { return k->off & MF_OFFSET_MASK; }
static inline int mf_key_cmp(const mf_key_t* a, const mf_key_t* b) {
    if (a->obj != b->obj) return a->obj < b->obj ? -1 : 1;
    return a->off < b->off ? -1 : a->off > b->off;
}
static inline mf_child_t* mf_children(const mf_buf_t* b) { return (mf_child_t*)(b->data + sizeof(mf_node_t)); }
static inline mf_item_t* mf_items(const mf_buf_t* b) { return (mf_item_t*)(b->data + sizeof(mf_node_t)); }

/* space.c */
/* Up to `want` blocks in a row, each with a count of 1 */
int mf_alloc(mf_fs_t* fs, uint32_t want, uint64_t* block, uint32_t* got);
int mf_ref_add(mf_fs_t* fs, uint64_t block, uint32_t count);
/* 1 if the count of the block is 0 now */
int mf_ref_drop(mf_fs_t* fs, uint64_t block);
/* For each block of a part whether it is in use now or in one of the two states on the disk */
int mf_used_counts(mf_fs_t* fs, uint64_t part, uint32_t used[]);
int mf_ref_count(mf_fs_t* fs, uint64_t block, uint32_t* count);
int mf_refs_buf(mf_fs_t* fs, const mf_super_t* from, int level, uint64_t index, mf_buf_t** out); /* 0 in *out: all zero */
int mf_refs_change(mf_fs_t* fs, int level, uint64_t index, mf_buf_t** out);
int64_t mf_available(const mf_fs_t* fs);
int mf_count_pinned(mf_fs_t* fs, uint64_t* pinned);
/* Start of an operation that takes at most `need` blocks. It may commit. */
int mf_begin(mf_fs_t* fs, mf_sub_t* s, uint32_t need, int frees);
/* End of it: passes rc on, and stops all writing if a change was left half done */
int mf_end(mf_fs_t* fs, int rc);

mf_tree_t mf_sub_tree(mf_sub_t* s);
int mf_broken(mf_fs_t* fs, int rc, const char* why);

#ifdef __cplusplus
}
#endif
#endif
