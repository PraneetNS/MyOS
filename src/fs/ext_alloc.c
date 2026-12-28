#include "ext.h"

/* Load the bitmap in block at into fs->map */
static int load_map(ext_fs_t* fs, uint64_t at) {
    if (fs->map_at == at && at != 0) return 0;
    fs->map_at = 0;
    int rc = block_read(fs->dev, at * fs->bs, fs->map, fs->bs);
    if (rc == 0) fs->map_at = at;
    return rc;
}

static int test_bit(const uint8_t* map, uint32_t i) {
    return map[i / 8] >> (i % 8) & 1;
}

/* First clear bit in from..end, or end */
static uint32_t find_clear(const uint8_t* map, uint32_t from, uint32_t end) {
    while (from < end) {
        if (from % 8 == 0 && map[from / 8] == 0xFF) from += 8;
        else if (test_bit(map, from)) from++;
        else return from;
    }
    return end;
}

/* Change n bits, which must all have the other value now, and write them */
static int change_bits(ext_fs_t* fs, uint64_t at, uint32_t first, uint32_t n, int set) {
    int rc = load_map(fs, at);
    if (rc != 0) return rc;
    for (uint32_t i = first; i < first + n; i++)
        if (test_bit(fs->map, i) == set) return ext_damaged(fs, set ? "free block is in use" : "block or inode freed twice");
    for (uint32_t i = first; i < first + n; i++) fs->map[i / 8] ^= (uint8_t)(1U << (i % 8));
    rc = block_write(fs->dev, at * fs->bs + first / 8, fs->map + first / 8, (first + n - 1) / 8 - first / 8 + 1);
    if (rc != 0) fs->map_at = 0; /* the copy in memory may be wrong now */
    return rc;
}

static uint32_t blocks_in_group(const ext_fs_t* fs, uint32_t g) {
    uint32_t left = (uint32_t)fs->blocks - ext_group_start(fs, g);
    return left < fs->bpg ? left : fs->bpg;
}

/* Mark up to want adjacent blocks as used, near goal if possible */
static int take_blocks(ext_fs_t* fs, uint32_t goal, uint32_t want, uint32_t* pb, uint32_t* n) {
    if (goal <= fs->first_data || goal >= fs->blocks) goal = fs->first_data;
    uint32_t g = (goal - fs->first_data) / fs->bpg, from = (goal - fs->first_data) % fs->bpg;
    /* One extra round looks at the start of the first group */
    for (uint32_t i = 0; i <= fs->groups; i++, g = g + 1 < fs->groups ? g + 1 : 0, from = 0) {
        ext_group_t gd;
        int rc = ext_group_read(fs, g, &gd);
        if (rc != 0) return rc;
        if (gd.free_blocks == 0) continue;
        rc = load_map(fs, gd.block_bitmap);
        if (rc != 0) return rc;
        uint32_t end = blocks_in_group(fs, g);
        uint32_t bit = find_clear(fs->map, from, end);
        if (bit == end) continue;
        uint32_t got = 1;
        while (got < want && bit + got < end && !test_bit(fs->map, bit + got)) got++;
        uint32_t start = ext_group_start(fs, g) + bit;
        if (ext_is_metadata(fs, start, got) || got > gd.free_blocks) return ext_damaged(fs, "block bitmap");
        rc = change_bits(fs, gd.block_bitmap, bit, got, 1);
        if (rc != 0) return rc;
        gd.free_blocks = (uint16_t)(gd.free_blocks - got);
        fs->free_blocks -= got;
        rc = ext_group_write(fs, g, &gd);
        if (rc != 0) return rc;
        *pb = start;
        *n = got;
        return 0;
    }
    return -ENOSPC;
}

/* Blocks pb..pb+n. The caller has made sure that nothing on the disk points to them. */
int ext_free_blocks(ext_fs_t* fs, uint32_t pb, uint32_t n) {
    if (n == 0) return 0;
    if (!ext_block_ok(fs, pb, n)) return ext_damaged(fs, "block number");
    while (n > 0) {
        uint32_t g = (pb - fs->first_data) / fs->bpg, bit = (pb - fs->first_data) % fs->bpg;
        uint32_t now = fs->bpg - bit < n ? fs->bpg - bit : n;
        ext_group_t gd;
        int rc = ext_group_read(fs, g, &gd);
        if (rc != 0) return rc;
        if (ext_is_metadata(fs, pb, now)) return ext_damaged(fs, "file uses metadata blocks");
        rc = change_bits(fs, gd.block_bitmap, bit, now, 0);
        if (rc != 0) return rc;
        gd.free_blocks = (uint16_t)(gd.free_blocks + now);
        fs->free_blocks += now;
        rc = ext_group_write(fs, g, &gd);
        if (rc != 0) return rc;
        pb += now;
        n -= now;
    }
    return 0;
}

int ext_release_window(ext_fs_t* fs) {
    uint32_t n = fs->win_len;
    fs->win_len = 0;
    return n && !fs->ro ? ext_free_blocks(fs, fs->win_start, n) : 0;
}

/*
 * Take up to want adjacent blocks for ei. A bitmap bit has to be on the disk before a
 * pointer to its block is. To avoid a flush for every small append, more blocks than
 * asked for are marked for a growing file, and the rest is given back when the file is
 * closed, on sync, or when another file grows. A power cut leaks them at worst.
 */
int ext_alloc_blocks(ext_inode_t* ei, uint32_t goal, uint32_t want, uint32_t* pb, uint32_t* n) {
    ext_fs_t* fs = ei->fs;
    if (fs->win_len && fs->win_ino != ei->ino) {
        int rc = ext_release_window(fs);
        if (rc != 0) return rc;
    }
    if (!fs->win_len) {
        uint32_t ask = want;
        if (S_ISREG(ei->raw.mode) && ei->size > 0 && ask < 32) ask = 32;
        if (ask > 256) ask = 256;
        uint32_t start = 0, got = 0;
        int rc = take_blocks(fs, goal, ask, &start, &got);
        if (rc != 0) return rc;
        fs->win_ino = ei->ino;
        fs->win_start = start;
        fs->win_len = got;
        rc = ext_barrier(fs);
        if (rc != 0) return rc;
    }
    *pb = fs->win_start;
    *n = want < fs->win_len ? want : fs->win_len;
    fs->win_start += *n;
    fs->win_len -= *n;
    return 0;
}

/* ---- inodes -------------------------------------------------------------- */

/* Files go into the group of their directory, new directories to where most space is */
int ext_alloc_inode(ext_fs_t* fs, uint32_t parent, int is_dir, uint32_t* ino) {
    uint32_t g = (parent - 1) / fs->ipg;
    ext_group_t gd;
    if (is_dir && parent == EXT_ROOT_INO) {
        uint32_t best = 0;
        for (uint32_t i = 0; i < fs->groups; i++) {
            int rc = ext_group_read(fs, i, &gd);
            if (rc != 0) return rc;
            if (gd.free_inodes && gd.free_blocks > best) {
                best = gd.free_blocks;
                g = i;
            }
        }
    }
    for (uint32_t i = 0; i < fs->groups; i++, g = g + 1 < fs->groups ? g + 1 : 0) {
        int rc = ext_group_read(fs, g, &gd);
        if (rc != 0) return rc;
        if (gd.free_inodes == 0) continue;
        uint32_t left = fs->sb->inodes_count > g * fs->ipg ? fs->sb->inodes_count - g * fs->ipg : 0;
        uint32_t end = left < fs->ipg ? left : fs->ipg;
        rc = load_map(fs, gd.inode_bitmap);
        if (rc != 0) return rc;
        uint32_t bit = find_clear(fs->map, 0, end);
        if (bit == end) continue;
        uint32_t found = g * fs->ipg + bit + 1;
        if (found < fs->first_ino) return ext_damaged(fs, "inode bitmap");
        rc = change_bits(fs, gd.inode_bitmap, bit, 1, 1);
        if (rc != 0) return rc;
        gd.free_inodes--;
        if (is_dir) gd.used_dirs++;
        fs->free_inodes--;
        rc = ext_group_write(fs, g, &gd);
        if (rc != 0) return rc;
        *ino = found;
        return 0;
    }
    return -ENOSPC;
}

int ext_free_inode(ext_fs_t* fs, uint32_t ino, int is_dir) {
    uint32_t g = (ino - 1) / fs->ipg;
    ext_group_t gd;
    int rc = ext_group_read(fs, g, &gd);
    if (rc != 0) return rc;
    rc = change_bits(fs, gd.inode_bitmap, (ino - 1) % fs->ipg, 1, 0);
    if (rc != 0) return rc;
    gd.free_inodes++;
    if (is_dir && gd.used_dirs) gd.used_dirs--;
    fs->free_inodes++;
    return ext_group_write(fs, g, &gd);
}

/*
 * Set the totals. The counters of a clean disk are right. After a power cut they may
 * not be, and a wrong zero would hide free space, so they are counted again.
 */
int ext_count_free(ext_fs_t* fs) {
    fs->free_blocks = 0;
    fs->free_inodes = 0;
    for (uint32_t g = 0; g < fs->groups; g++) {
        ext_group_t gd;
        int rc = ext_group_read(fs, g, &gd);
        if (rc != 0) return rc;
        if (!fs->was_clean) {
            uint32_t blocks = 0, inodes = 0, end = blocks_in_group(fs, g);
            rc = load_map(fs, gd.block_bitmap);
            if (rc != 0) return rc;
            for (uint32_t i = find_clear(fs->map, 0, end); i < end; i = find_clear(fs->map, i + 1, end)) blocks++;
            rc = load_map(fs, gd.inode_bitmap);
            if (rc != 0) return rc;
            for (uint32_t i = find_clear(fs->map, 0, fs->ipg); i < fs->ipg; i = find_clear(fs->map, i + 1, fs->ipg)) inodes++;
            if (blocks != gd.free_blocks || inodes != gd.free_inodes) {
                gd.free_blocks = (uint16_t)blocks;
                gd.free_inodes = (uint16_t)inodes;
                rc = ext_group_write(fs, g, &gd);
                if (rc != 0) return rc;
            }
        }
        fs->free_blocks += gd.free_blocks;
        fs->free_inodes += gd.free_inodes;
    }
    return 0;
}
