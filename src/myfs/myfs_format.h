#ifndef MYFS_FORMAT_H
#define MYFS_FORMAT_H

/*
 * MyFS on the disk. The design and its reasons are in docs/myfs.md. Everything is
 * little-endian, as the only processors MyOS runs on.
 */

#include <stdint.h>

#define MF_BLOCK        4096U
#define MF_VERSION      1U
#define MF_SUPER_MAGIC  0x3153465F594DULL       /* "MY_FS1" */
#define MF_NODE_MAGIC   0x4E46594DU             /* "MYFN": a node of a tree */
#define MF_REFS_MAGIC   0x5246594DU             /* "MYFR": counts */
#define MF_RIDX_MAGIC   0x4946594DU             /* "MYFI": pointers to counts */

#define MF_SLOTS        4U                      /* superblocks in each of the two groups */
#define MF_FIRST_SUPER  16U                     /* block: 64 KB are free for boot code */
#define MF_FIRST_DATA   (MF_FIRST_SUPER + MF_SLOTS)
#define MF_MIN_BLOCKS   1024U                   /* 4 MB */
#define MF_MAX_BLOCKS   (1ULL << 32)            /* 16 TB */

/* Whoever points to a block knows its checksum and when it was written */
typedef struct {
    uint64_t block_gen;     /* block: 48 bits; the low 16 of the generation */
    uint32_t gen_high;      /* the high 32 of the generation */
    uint32_t crc;
} mf_ptr_t;

static inline uint64_t mf_ptr_block(const mf_ptr_t* p) { return p->block_gen & 0xFFFFFFFFFFFFULL; }
static inline uint64_t mf_ptr_gen(const mf_ptr_t* p) { return ((uint64_t)p->gen_high << 16) | (p->block_gen >> 48); }
static inline mf_ptr_t mf_make_ptr(uint64_t block, uint64_t gen, uint32_t crc) {
    mf_ptr_t p = { block | (gen << 48), (uint32_t)(gen >> 16), crc };
    return p;
}

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t crc;           /* of this block, with 0 here */
    uint8_t uuid[16];
    uint64_t gen;
    uint64_t prev_gen;      /* the state before this one, whose blocks are still untouched */
    uint64_t blocks;
    uint64_t free;          /* blocks with a count of 0 */
    mf_ptr_t root;          /* tree of the subvolumes */
    mf_ptr_t refs;          /* top of the reference table */
    uint8_t root_level;
    uint8_t refs_level;     /* levels of pointers above the counts, at least 1 */
    uint8_t pad[6];
    uint64_t compat, ro_compat, incompat; /* features */
    uint8_t hash_key[16];   /* for the names in folders */
    uint64_t next_subvol;
    uint8_t reserved[64];   /* for encryption */
} mf_super_t;

/* ---- nodes ---- */

typedef struct {
    uint32_t magic;
    uint16_t count;
    uint8_t level;          /* 0: leaf */
    uint8_t pad0;
    uint8_t uuid[16];
    uint64_t block;         /* its own number: finds blocks written to the wrong place */
    uint64_t owner;         /* subvolume that wrote it, 0 for the root tree. For fsck */
    uint64_t gen;
    uint32_t data;          /* leaf: lowest byte in use by contents */
    uint8_t pad1[12];
} mf_node_t;

typedef struct {
    uint64_t obj;
    uint64_t off;           /* type in the upper 8 bits */
} mf_key_t;

typedef struct { mf_key_t key; mf_ptr_t ptr; } mf_child_t;                  /* inner nodes */
typedef struct { mf_key_t key; uint16_t at, len; } __attribute__((packed)) mf_item_t; /* leaves */

#define MF_ROOM         (MF_BLOCK - sizeof(mf_node_t))
#define MF_FANOUT       (MF_ROOM / sizeof(mf_child_t))
#define MF_ITEM_MAX     1990U   /* two of them always fit into a leaf */
#define MF_LEVELS       8

/* ---- reference table ---- */

typedef struct {
    uint32_t magic;
    uint32_t level;         /* 0: counts */
    uint64_t index;         /* which one of its level */
} mf_refs_t;

#define MF_COUNTS       ((MF_BLOCK - sizeof(mf_refs_t)) / 4)                /* 1020 */
#define MF_RIDX         ((MF_BLOCK - sizeof(mf_refs_t)) / sizeof(mf_ptr_t)) /* 255 */

/* ---- items ---- */

enum {
    MF_T_SUBVOL = 1,        /* root tree: obj is the subvolume */
    MF_T_ORPHAN = 1,        /* obj MF_OBJ_ORPHANS, offset inode: finish deleting or truncating */
    MF_T_INODE = 2,
    MF_T_NAME = 3,          /* offset: hash of the name */
    MF_T_TARGET = 4,        /* of a symbolic link */
    MF_T_XATTR = 5,         /* offset: hash of the name */
    MF_T_INLINE = 6,        /* contents of a small file */
    MF_T_EXTENT = 7,        /* offset: block in the file */
};
#define MF_OFFSET_MASK  0x00FFFFFFFFFFFFFFULL
#define MF_OBJ_ORPHANS  1ULL
#define MF_ROOT_INO     2ULL
#define MF_FIRST_INO    3ULL

typedef struct {
    mf_ptr_t root;
    uint64_t made;          /* generation in which it was made */
    uint64_t parent;        /* subvolume it was copied from */
    uint64_t used;          /* blocks it refers to */
    uint64_t fresh;         /* of these, written since it was made */
    uint64_t quota_used, quota_fresh; /* 0: none */
    uint64_t next_ino;
    uint32_t flags;
    uint8_t level;
    uint8_t name_len;
    uint8_t pad[2];
    char name[64];
} mf_subvol_item_t;
#define MF_SUB_READONLY 1U
#define MF_SUB_DYING    2U  /* being deleted */

typedef struct { int64_t sec; uint32_t nsec; uint32_t pad; } mf_time_t;

typedef struct {
    uint32_t mode, uid, gid, links;
    uint64_t size;
    uint64_t blocks;        /* of data */
    mf_time_t atime, mtime, ctime, btime;
    uint64_t parent;        /* of a folder */
    uint32_t flags;
    uint32_t pad;
} mf_inode_t;               /* the size of a folder is the number of its names */
#define MF_INO_INLINE   1U  /* the contents are in an MF_T_INLINE item */
#define MF_INO_CUT      2U  /* blocks behind the end are still to be freed */

/* Several names with the same hash follow each other in one item */
typedef struct {
    uint64_t ino;
    uint8_t type;           /* MF_DT_* */
    uint8_t slot;           /* 0..63, stays while others come and go: the low bits of its position */
    uint8_t len;
} __attribute__((packed)) mf_name_t;
#define MF_NAME_SLOTS   64U
enum { MF_DT_FILE = 1, MF_DT_DIR = 2, MF_DT_LINK = 3 };

typedef struct {
    uint8_t name_len;
    uint16_t value_len;
} __attribute__((packed)) mf_xattr_t;

typedef struct {
    uint64_t block;
    uint64_t gen;
    uint32_t count;
    uint32_t pad;
    uint32_t crc[];
} __attribute__((packed)) mf_extent_t; /* items start at any byte */

#define MF_EXTENT_MAX   128U    /* blocks */
#define MF_INLINE_MAX   1900U   /* bytes of a small file, link target or attribute value */
#define MF_NAME_MAX     255U
#define MF_MAX_SIZE     (1ULL << 44)    /* 16 TB: more does not fit on a disk; holes count */

#ifdef __cplusplus
#define _Static_assert static_assert
#endif
_Static_assert(sizeof(mf_ptr_t) == 16, "pointer");
_Static_assert(sizeof(mf_node_t) == 64, "node header");
_Static_assert(sizeof(mf_child_t) == 32 && MF_FANOUT == 126, "inner node");
_Static_assert(sizeof(mf_item_t) == 20, "leaf item");
_Static_assert(sizeof(mf_refs_t) == 16 && MF_COUNTS == 1020 && MF_RIDX == 255, "reference table");
_Static_assert(sizeof(mf_super_t) <= 512, "the superblock fits into a sector");
_Static_assert(2 * (MF_ITEM_MAX + sizeof(mf_item_t)) <= MF_ROOM, "two items fit");

#endif
