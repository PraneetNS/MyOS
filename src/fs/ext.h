#ifndef EXT_H
#define EXT_H

/*
 * ext2 (read and write), ext3 and ext4 (read only).
 *
 * ext_super.c  mounting, superblock, group descriptors, checksums
 * ext_alloc.c  block and inode bitmaps
 * ext_inode.c  inodes in memory, block mapping, file data, truncate
 * ext_dir.c    directory blocks
 * ext.c        fs_ops and filesystem_t
 *
 * Locking: one mutex per mount, taken only in ext.c. Everything below it runs with
 * the lock held and never calls back into the VFS. Caller buffers are touched
 * without the lock, because they can be user memory whose page fault reads a file.
 *
 * Crash order. Metadata is written at once, and ext_barrier() stands between two
 * writes where the second must not reach the disk alone:
 *   use:   bitmap bit, initialized block or inode | pointer or directory entry
 *   free:  pointer or directory entry removed     | bitmap bit
 * So a power cut can leak blocks and inodes or leave wrong counters, which e2fsck
 * repairs, but no entry names a free inode and no block has two owners.
 */

#include "driver.h"
#include "filesystem.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "errno.h"
#include <string.h>

#define EXT_ROOT_INO   2U
#define EXT_LINK_MAX   32000U
#define EXT_MAX_SIZE   0xFFFFFFFFU  /* fs_ops offsets have 32 bits */
#define EXT_LINK_TEXT  511U         /* longest link target the VFS follows */

/* s_state */
#define EXT_VALID_FS 1U
#define EXT_ERROR_FS 2U

/* Compatible features that matter here */
#define EXT_COMPAT_JOURNAL       0x0004U
#define EXT_COMPAT_RESIZE_INODE  0x0010U
#define EXT_COMPAT_SPARSE_SUPER2 0x0200U

/* Incompatible features: any other one means that the disk cannot be read */
#define EXT_INCOMPAT_FILETYPE  0x0002U
#define EXT_INCOMPAT_RECOVER   0x0004U
#define EXT_INCOMPAT_META_BG   0x0010U
#define EXT_INCOMPAT_EXTENTS   0x0040U
#define EXT_INCOMPAT_64BIT     0x0080U
#define EXT_INCOMPAT_MMP       0x0100U
#define EXT_INCOMPAT_FLEX_BG   0x0200U
#define EXT_INCOMPAT_EA_INODE  0x0400U
#define EXT_INCOMPAT_CSUM_SEED 0x2000U
#define EXT_INCOMPAT_LARGEDIR  0x4000U
#define EXT2_INCOMPAT (EXT_INCOMPAT_FILETYPE | EXT_INCOMPAT_META_BG)
#define EXT3_INCOMPAT (EXT2_INCOMPAT | EXT_INCOMPAT_RECOVER)
#define EXT4_INCOMPAT (EXT3_INCOMPAT | EXT_INCOMPAT_EXTENTS | EXT_INCOMPAT_64BIT | EXT_INCOMPAT_MMP | \
                       EXT_INCOMPAT_FLEX_BG | EXT_INCOMPAT_EA_INODE | EXT_INCOMPAT_CSUM_SEED | EXT_INCOMPAT_LARGEDIR)

/* Read-only compatible features: any other one forbids writing */
#define EXT_RO_SPARSE_SUPER  0x0001U
#define EXT_RO_LARGE_FILE    0x0002U
#define EXT_RO_BTREE_DIR     0x0004U
#define EXT_RO_METADATA_CSUM 0x0400U
#define EXT2_RO_COMPAT (EXT_RO_SPARSE_SUPER | EXT_RO_LARGE_FILE | EXT_RO_BTREE_DIR)

/* Inode flags */
#define EXT_FL_IMMUTABLE 0x00000010U
#define EXT_FL_APPEND    0x00000020U
#define EXT_FL_INDEX     0x00001000U
#define EXT_FL_HUGE_FILE 0x00040000U
#define EXT_FL_EXTENTS   0x00080000U

typedef struct {
    uint32_t inodes_count, blocks_count, r_blocks_count, free_blocks, free_inodes, first_data_block;
    uint32_t log_block_size, log_cluster_size, blocks_per_group, clusters_per_group, inodes_per_group;
    uint32_t mtime, wtime;
    uint16_t mnt_count, max_mnt_count, magic, state, errors, minor_rev;
    uint32_t lastcheck, checkinterval, creator_os, rev_level;
    uint16_t def_resuid, def_resgid;
    uint32_t first_ino;
    uint16_t inode_size, block_group_nr;
    uint32_t compat, incompat, ro_compat;
    uint8_t  uuid[16];
    char     volume_name[16], last_mounted[64];
    uint32_t algo_bitmap;
    uint8_t  prealloc[2];
    uint16_t reserved_gdt_blocks;
    uint8_t  journal_uuid[16];
    uint32_t journal_inum, journal_dev, last_orphan, hash_seed[4];
    uint8_t  def_hash_version, jnl_backup_type;
    uint16_t desc_size;
    uint32_t default_mount_opts, first_meta_bg, mkfs_time, jnl_blocks[17];
    uint32_t blocks_count_hi, r_blocks_count_hi, free_blocks_hi;
    uint16_t min_extra_isize, want_extra_isize;
    uint8_t  unused1[0x24C - 0x160];
    uint32_t backup_bgs[2];
    uint8_t  unused2[0x270 - 0x254];
    uint32_t checksum_seed;
    uint8_t  unused3[0x3FC - 0x274];
    uint32_t checksum;
} __attribute__((packed)) ext_super_t;
_Static_assert(sizeof(ext_super_t) == 1024, "ext superblock layout");
_Static_assert(__builtin_offsetof(ext_super_t, blocks_count_hi) == 0x150, "ext superblock layout");

typedef struct {
    uint32_t block_bitmap, inode_bitmap, inode_table;
    uint16_t free_blocks, free_inodes, used_dirs, flags;
    uint32_t exclude_bitmap;
    uint16_t block_csum, inode_csum, itable_unused, checksum;
    uint32_t block_bitmap_hi, inode_bitmap_hi, inode_table_hi; /* only with 64-byte descriptors */
    uint8_t  rest[20];
} __attribute__((packed)) ext_group_t;
_Static_assert(sizeof(ext_group_t) == 64, "ext group descriptor layout");

typedef struct {
    uint16_t mode, uid;
    uint32_t size, atime, ctime, mtime, dtime;
    uint16_t gid, links;
    uint32_t blocks, flags, version;
    uint32_t block[15];
    uint32_t generation, file_acl, size_high, faddr;
    uint16_t blocks_high, file_acl_high, uid_high, gid_high, checksum, unused;
    /* From here on only in inodes larger than 128 bytes */
    uint16_t extra_isize, checksum_high;
    uint32_t ctime_extra, mtime_extra, atime_extra, crtime, crtime_extra;
} __attribute__((packed)) ext_raw_inode_t;
_Static_assert(__builtin_offsetof(ext_raw_inode_t, extra_isize) == 128, "ext inode layout");

typedef struct {
    uint32_t ino;
    uint16_t rec_len;
    uint8_t  name_len, type;
    char     name[];
} __attribute__((packed)) ext_dirent_t;

typedef struct ext_fs ext_fs_t;

typedef struct ext_inode {
    ext_fs_t* fs;
    uint32_t ino;
    int refs;               /* vnodes plus running operations */
    vnode_t* vn;            /* the vnode that lookups share, or 0 */
    uint32_t size;          /* at most EXT_MAX_SIZE */
    int too_large;          /* the real size does not fit: contents are refused */
    ext_raw_inode_t raw;
    uint32_t goal;          /* where the next new block should go, or 0 */
    uint32_t find_hint;     /* directory block where the last search ended */
    uint32_t space_hint;    /* no directory block before this one is worth trying */
    uint32_t ext_lb, ext_len; /* the extent used last */
    uint64_t ext_pb;        /* 0: not written yet, reads as zeros */
    struct ext_inode* next;
} ext_inode_t;

struct ext_fs {
    block_device_t* dev;
    kmutex_t lock;
    const char* type;
    int ro;
    int csum;               /* metadata_csum */
    uint32_t csum_seed;
    int was_clean;
    uint32_t complaints;    /* bounds the log of a damaged disk */
    uint32_t dev_id;
    uint32_t bs, ptrs;      /* block size, block pointers per block */
    uint64_t blocks;
    uint32_t first_data, bpg, ipg, groups, first_ino, inode_size, desc_size, desc_per_block, desc_blocks;
    uint64_t free_blocks;   /* totals; the disk copy is updated by sync and unmount */
    uint32_t free_inodes;
    ext_super_t* sb;
    uint8_t* buf;           /* one block: directory scans and partial blocks */
    uint8_t* map;           /* one block: the bitmap at map_at */
    uint64_t map_at;
    ext_inode_t* inodes;
    /* Blocks already marked as used for the file that grew last, see ext_alloc_blocks */
    uint32_t win_ino, win_start, win_len;
};

/* A directory entry found on the disk */
typedef struct {
    uint64_t pb;            /* block */
    uint32_t off, rec_len;
    uint32_t prev;          /* offset of the entry before it, or ~0 */
    uint32_t prev_len;
    uint32_t ino;
} ext_slot_t;

/* ext_super.c */
uint32_t ext_crc32c(uint32_t crc, const void* data, uint32_t len);
int  ext_group_read(ext_fs_t* fs, uint32_t g, ext_group_t* gd);
int  ext_group_write(ext_fs_t* fs, uint32_t g, const ext_group_t* gd);
int  ext_is_metadata(ext_fs_t* fs, uint32_t pb, uint32_t n);
int  ext_damaged(ext_fs_t* fs, const char* what);
int  ext_barrier(ext_fs_t* fs);
int  ext_write_super(ext_fs_t* fs);
int  ext_probe_type(block_device_t* dev);  /* 2, 3, 4 or 0 */
int  ext_open(block_device_t* dev, int type, int read_only, ext_fs_t** out);
int  ext_close(ext_fs_t* fs);

static inline uint32_t ext_group_start(const ext_fs_t* fs, uint32_t g) {
    return fs->first_data + g * fs->bpg;
}

static inline int ext_block_ok(const ext_fs_t* fs, uint64_t pb, uint32_t n) {
    return pb > fs->first_data && pb < fs->blocks && n <= fs->blocks - pb;
}

/* ext_alloc.c */
int  ext_alloc_blocks(ext_inode_t* ei, uint32_t goal, uint32_t want, uint32_t* pb, uint32_t* n);
int  ext_free_blocks(ext_fs_t* fs, uint32_t pb, uint32_t n);
int  ext_release_window(ext_fs_t* fs);
int  ext_alloc_inode(ext_fs_t* fs, uint32_t parent, int is_dir, uint32_t* ino);
int  ext_free_inode(ext_fs_t* fs, uint32_t ino, int is_dir);
int  ext_count_free(ext_fs_t* fs);

/* ext_inode.c */
uint32_t ext_now(void);
int  ext_iget(ext_fs_t* fs, uint32_t ino, ext_inode_t** out);
void ext_iput(ext_inode_t* ei);
int  ext_iwrite(ext_inode_t* ei);
int  ext_inew(ext_inode_t* dir, uint32_t mode, ext_inode_t** out);
int  ext_peek(ext_fs_t* fs, uint32_t ino, uint32_t* mode, uint32_t* size);
void ext_touch(ext_inode_t* ei, int modified);
void ext_set_size(ext_inode_t* ei, uint32_t size);
int  ext_map(ext_inode_t* ei, uint32_t lb, uint32_t want, uint64_t* pb, uint32_t* run);
int  ext_append_block(ext_inode_t* ei, const void* data);
int  ext_read_data(ext_inode_t* ei, uint32_t off, uint8_t* dst, uint32_t count);
int  ext_write_data(ext_inode_t* ei, uint32_t off, const uint8_t* src, uint32_t count);
int  ext_resize(ext_inode_t* ei, uint32_t size);
int  ext_fast_symlink(const ext_inode_t* ei);

/* ext_dir.c */
int  ext_dir_find(ext_inode_t* dir, const char* name, ext_slot_t* slot);
int  ext_dir_add(ext_inode_t* dir, const char* name, uint32_t ino, uint32_t mode);
int  ext_dir_remove(ext_inode_t* dir, const ext_slot_t* slot);
int  ext_dir_point(ext_inode_t* dir, const ext_slot_t* slot, uint32_t ino, uint32_t mode);
int  ext_dir_is_empty(ext_inode_t* dir);  /* 1, 0 or -errno */
int  ext_dir_init(ext_inode_t* dir, uint32_t parent);
int  ext_dir_next(ext_inode_t* dir, uint32_t at, struct dirent* e, uint32_t* next); /* 1, 0 or -errno */

#endif
