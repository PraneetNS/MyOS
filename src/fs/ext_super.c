#include "ext.h"

/* CRC-32C with a small table: 16 entries, four bits per step */
uint32_t ext_crc32c(uint32_t crc, const void* data, uint32_t len) {
    static const uint32_t table[16] = {
        0x00000000, 0x105EC76F, 0x20BD8EDE, 0x30E349B1, 0x417B1DBC, 0x5125DAD3, 0x61C69362, 0x7198540D,
        0x82F63B78, 0x92A8FC17, 0xA24BB5A6, 0xB21572C9, 0xC38D26C4, 0xD3D3E1AB, 0xE330A81A, 0xF36E6F75,
    };
    const uint8_t* p = data;
    while (len--) {
        crc ^= *p++;
        crc = crc >> 4 ^ table[crc & 15];
        crc = crc >> 4 ^ table[crc & 15];
    }
    return crc;
}

int ext_barrier(ext_fs_t* fs) {
    return block_flush(fs->dev);
}

int ext_write_super(ext_fs_t* fs) {
    fs->sb->free_blocks = (uint32_t)fs->free_blocks;
    fs->sb->free_inodes = fs->free_inodes;
    fs->sb->wtime = ext_now();
    return block_write(fs->dev, 1024, fs->sb, sizeof(*fs->sb));
}

/* Something on a writable disk contradicts itself. Stop writing before it gets worse. */
int ext_damaged(ext_fs_t* fs, const char* what) {
    if (!fs->ro || fs->complaints++ < 8)
        kprintf("[ext] %s: damaged: %s%s\n", fs->dev->name, what, fs->ro ? "" : "; now read-only, run e2fsck");
    if (!fs->ro) {
        fs->ro = 1;
        fs->sb->state |= EXT_ERROR_FS;
        ext_write_super(fs);
    }
    return -EIO;
}

/* ---- group descriptors --------------------------------------------------- */

static int is_power_of(uint32_t n, uint32_t base) {
    while (n > 1 && n % base == 0) n /= base;
    return n == 1;
}

static int has_super(const ext_fs_t* fs, uint32_t g) {
    if (g == 0) return 1;
    if (fs->sb->compat & EXT_COMPAT_SPARSE_SUPER2) return g == fs->sb->backup_bgs[0] || g == fs->sb->backup_bgs[1];
    if (!(fs->sb->ro_compat & EXT_RO_SPARSE_SUPER)) return 1;
    return is_power_of(g, 3) || is_power_of(g, 5) || is_power_of(g, 7);
}

static uint64_t group_offset(const ext_fs_t* fs, uint32_t g) {
    uint32_t nr = g / fs->desc_per_block;
    uint64_t block;
    if (!(fs->sb->incompat & EXT_INCOMPAT_META_BG) || nr < fs->sb->first_meta_bg) {
        block = (fs->bs == 1024 ? 2U : 1U) + (uint64_t)nr; /* after the superblock */
    } else {
        uint32_t first = nr * fs->desc_per_block;
        block = fs->first_data + (uint64_t)first * fs->bpg + (uint32_t)has_super(fs, first);
        if (fs->bs == 1024 && fs->first_data == 0 && first == 0) block++; /* block 0 is the boot block */
    }
    return block * fs->bs + (uint64_t)(g % fs->desc_per_block) * fs->desc_size;
}

int ext_group_read(ext_fs_t* fs, uint32_t g, ext_group_t* gd) {
    if (g >= fs->groups) return -EIO;
    uint32_t len = fs->desc_size < sizeof(*gd) ? fs->desc_size : sizeof(*gd);
    memset(gd, 0, sizeof(*gd));
    int rc = block_read(fs->dev, group_offset(fs, g), gd, len);
    if (rc != 0) return rc == -EINVAL ? -EIO : rc;
    if (fs->csum && fs->desc_size <= sizeof(*gd)) {
        uint16_t want = gd->checksum;
        gd->checksum = 0;
        uint32_t crc = ext_crc32c(fs->csum_seed, &g, 4);
        gd->checksum = want;
        uint16_t zero = 0;
        crc = ext_crc32c(crc, gd, __builtin_offsetof(ext_group_t, checksum));
        crc = ext_crc32c(crc, &zero, 2);
        if (fs->desc_size > 32) crc = ext_crc32c(crc, &gd->block_bitmap_hi, fs->desc_size - 32);
        if ((crc & 0xFFFF) != want) return ext_damaged(fs, "group descriptor checksum");
    }
    return 0;
}

/* Only ext2 is written, so descriptors have 32 bytes and no checksum */
int ext_group_write(ext_fs_t* fs, uint32_t g, const ext_group_t* gd) {
    return block_write(fs->dev, group_offset(fs, g), gd, 32);
}

static int overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) {
    return a < b + bn && b < a + an;
}

/* 1 if blocks pb..pb+n, all in one group, hold superblocks, descriptors, bitmaps or inodes */
int ext_is_metadata(ext_fs_t* fs, uint32_t pb, uint32_t n) {
    uint32_t g = (pb - fs->first_data) / fs->bpg, start = ext_group_start(fs, g);
    int meta_bg = (fs->sb->incompat & EXT_INCOMPAT_META_BG) != 0;
    uint32_t head = 0;
    if (has_super(fs, g)) {
        head = 1;
        if (!meta_bg) head += fs->desc_blocks;
        else head += fs->sb->first_meta_bg < fs->desc_blocks ? fs->sb->first_meta_bg : fs->desc_blocks;
        if (fs->sb->compat & EXT_COMPAT_RESIZE_INODE) head += fs->sb->reserved_gdt_blocks;
    }
    if (meta_bg && g / fs->desc_per_block >= fs->sb->first_meta_bg) {
        uint32_t i = g % fs->desc_per_block;
        if (i == 0 || i == 1 || i == fs->desc_per_block - 1) head++;
    }
    if (head && overlap(pb, n, start, head)) return 1;
    ext_group_t gd;
    int rc = ext_group_read(fs, g, &gd);
    if (rc != 0) return rc;
    return overlap(pb, n, gd.block_bitmap, 1) || overlap(pb, n, gd.inode_bitmap, 1) ||
           overlap(pb, n, gd.inode_table, ((uint64_t)fs->ipg * fs->inode_size + fs->bs - 1) / fs->bs);
}

/* ---- mounting ------------------------------------------------------------ */

static int type_of(const ext_super_t* sb) {
    if (sb->magic != 0xEF53) return 0;
    if (sb->rev_level == 0) return 2;
    if ((sb->incompat & ~EXT3_INCOMPAT) || (sb->ro_compat & ~EXT2_RO_COMPAT)) return 4;
    return sb->compat & EXT_COMPAT_JOURNAL ? 3 : 2;
}

int ext_probe_type(block_device_t* dev) {
    ext_super_t* sb = kmalloc(sizeof(*sb));
    if (!sb) return 0;
    int type = block_read(dev, 1024, sb, sizeof(*sb)) == 0 ? type_of(sb) : 0;
    kfree(sb);
    return type;
}

/* Every number that later code divides by, shifts by or uses as an address */
static int check_layout(ext_fs_t* fs, int type) {
    ext_super_t* sb = fs->sb;
    if (sb->magic != 0xEF53) return -EINVAL;
    if (sb->rev_level == 0) { /* these fields did not exist yet */
        sb->first_ino = 11;
        sb->inode_size = 128;
        sb->compat = sb->incompat = sb->ro_compat = 0;
    }
    uint32_t known = type == 2 ? EXT2_INCOMPAT : type == 3 ? EXT3_INCOMPAT : EXT4_INCOMPAT;
    if (sb->incompat & ~known) {
        kprintf("[ext] %s: %s cannot read this disk, unsupported features 0x%x\n", fs->dev->name, fs->type, sb->incompat & ~known);
        return -EINVAL;
    }
    if (type == 3 && !(sb->compat & EXT_COMPAT_JOURNAL)) return -EINVAL;
    if (sb->log_block_size > 2) return -EINVAL; /* 1, 2 or 4 KB */
    fs->bs = 1024U << sb->log_block_size;
    fs->ptrs = fs->bs / 4;
    int wide = (sb->incompat & EXT_INCOMPAT_64BIT) != 0;
    fs->blocks = sb->blocks_count | (wide ? (uint64_t)sb->blocks_count_hi << 32 : 0);
    fs->first_data = sb->first_data_block;
    fs->bpg = sb->blocks_per_group;
    fs->ipg = sb->inodes_per_group;
    fs->first_ino = sb->first_ino;
    fs->inode_size = sb->inode_size;
    fs->desc_size = wide ? sb->desc_size : 32;
    if (fs->first_data > 1 || (fs->bs > 1024 && fs->first_data != 0)) return -EINVAL;
    if (fs->blocks <= (uint64_t)fs->first_data + 1 || fs->blocks > fs->dev->sectors * BLOCK_SECTOR / fs->bs) return -EINVAL;
    if (fs->bpg == 0 || fs->ipg == 0 || fs->ipg > fs->bs * 8) return -EINVAL;
    if (fs->inode_size < 128 || fs->inode_size > fs->bs || (fs->inode_size & (fs->inode_size - 1))) return -EINVAL;
    if (fs->desc_size < 32 || fs->desc_size > fs->bs || (fs->desc_size & (fs->desc_size - 1)) || (wide && fs->desc_size < 64)) return -EINVAL;
    uint64_t groups = (fs->blocks - fs->first_data + fs->bpg - 1) / fs->bpg;
    if (groups > 0xFFFFFFFFU / fs->ipg) return -EINVAL;
    fs->groups = (uint32_t)groups;
    if (sb->inodes_count < fs->first_ino || sb->inodes_count > fs->groups * fs->ipg || fs->first_ino < 3) return -EINVAL;
    fs->desc_per_block = fs->bs / fs->desc_size;
    fs->desc_blocks = (fs->groups + fs->desc_per_block - 1) / fs->desc_per_block;
    if (type == 4 && (sb->ro_compat & EXT_RO_METADATA_CSUM)) {
        if (ext_crc32c(~0U, sb, __builtin_offsetof(ext_super_t, checksum)) != sb->checksum) {
            kprintf("[ext] %s: superblock checksum is wrong\n", fs->dev->name);
            return -EINVAL;
        }
        fs->csum = 1;
        fs->csum_seed = sb->incompat & EXT_INCOMPAT_CSUM_SEED ? sb->checksum_seed : ext_crc32c(~0U, sb->uuid, 16);
    }
    return 0;
}

/* Stricter rules before the first write: a wrong address here would destroy data */
static int check_writable(ext_fs_t* fs) {
    ext_super_t* sb = fs->sb;
    const char* why = 0;
    if (sb->ro_compat & ~EXT2_RO_COMPAT) why = "it has features that only allow reading";
    else if (sb->state & EXT_ERROR_FS) why = "it is marked as damaged, run e2fsck";
    else if (sb->last_orphan) why = "it has unfinished deletions, run e2fsck";
    else if (sb->rev_level > 1) why = "unknown revision";
    if (why) {
        kprintf("[ext] %s: not mounted for writing: %s. Reading works with mount -r\n", fs->dev->name, why);
        return -EROFS;
    }
    if (fs->bpg > fs->bs * 8 || fs->bpg % 8 != 0 || sb->first_meta_bg > fs->desc_blocks) return -EINVAL;
    if ((fs->bs == 1024) != (fs->first_data == 1)) return -EINVAL;
    uint32_t table = (fs->ipg * fs->inode_size + fs->bs - 1) / fs->bs;
    for (uint32_t g = 0; g < fs->groups; g++) {
        ext_group_t gd;
        int rc = ext_group_read(fs, g, &gd);
        if (rc != 0) return rc;
        uint64_t start = ext_group_start(fs, g), end = start + fs->bpg;
        if (end > fs->blocks) end = fs->blocks;
        if (gd.block_bitmap < start || gd.block_bitmap >= end || gd.inode_bitmap < start || gd.inode_bitmap >= end ||
            gd.inode_table < start || gd.inode_table >= end || table > end - gd.inode_table ||
            gd.block_bitmap == gd.inode_bitmap ||
            overlap(gd.block_bitmap, 1, gd.inode_table, table) || overlap(gd.inode_bitmap, 1, gd.inode_table, table)) {
            kprintf("[ext] %s: group %u has impossible addresses, run e2fsck\n", fs->dev->name, g);
            return -EINVAL;
        }
    }
    return 0;
}

static void destroy(ext_fs_t* fs) {
    kmutex_destroy(&fs->lock);
    kfree(fs->sb);
    kfree(fs->buf);
    kfree(fs->map);
    kfree(fs);
}

int ext_open(block_device_t* dev, int type, int read_only, ext_fs_t** out) {
    static uint32_t s_next_id;
    ext_fs_t* fs = kmalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(*fs));
    fs->dev = dev;
    fs->type = type == 2 ? "ext2" : type == 3 ? "ext3" : "ext4";
    fs->ro = 1; /* until everything has been checked */
    kmutex_init(&fs->lock, "ext");
    int rc = -ENOMEM;
    fs->sb = kmalloc(sizeof(*fs->sb));
    if (!fs->sb) goto fail;
    rc = block_read(dev, 1024, fs->sb, sizeof(*fs->sb));
    if (rc != 0) goto fail;
    rc = check_layout(fs, type);
    if (rc != 0) goto fail;
    rc = -ENOMEM;
    fs->buf = kmalloc(fs->bs);
    fs->map = kmalloc(fs->bs);
    if (!fs->buf || !fs->map) goto fail;
    fs->dev_id = 0x800 + __sync_fetch_and_add(&s_next_id, 1) % 0x10000;
    if (fs->sb->incompat & EXT_INCOMPAT_RECOVER)
        kprintf("[ext] %s: the journal needs recovery, which is not supported. Read-only, showing the state on the disk\n", dev->name);

    if (!read_only) {
        rc = check_writable(fs);
        if (rc != 0) goto fail;
        fs->was_clean = (fs->sb->state & EXT_VALID_FS) != 0;
        if (!fs->was_clean) kprintf("[ext] %s: was not unmounted cleanly, running e2fsck is recommended\n", dev->name);
        rc = ext_count_free(fs);
        if (rc != 0) goto fail;
        fs->ro = 0;
        fs->sb->state &= (uint16_t)~EXT_VALID_FS; /* until unmount */
        fs->sb->mnt_count++;
        fs->sb->mtime = ext_now();
        rc = ext_write_super(fs);
        if (rc == 0) rc = ext_barrier(fs);
        if (rc != 0) goto fail;
    }
    *out = fs;
    return 0;
fail:
    destroy(fs);
    return rc;
}

/* No inode is in use any more */
int ext_close(ext_fs_t* fs) {
    int rc = 0;
    if (!fs->ro) {
        rc = ext_barrier(fs);
        /* A disk that was already unclean stays marked, because nobody has checked it */
        if (fs->was_clean && rc == 0) fs->sb->state |= EXT_VALID_FS;
        int r = ext_write_super(fs);
        if (rc == 0) rc = r;
    }
    destroy(fs);
    return rc;
}
