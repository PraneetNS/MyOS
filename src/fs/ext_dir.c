#include "ext.h"

/*
 * Directories are read and changed linearly, also those with a hash index: its blocks
 * look like empty space to this code. The first change drops the index (Linux ext2
 * does the same; e2fsck -D builds a new one).
 */

static uint32_t entry_size(uint32_t name_len) {
    return (8 + name_len + 3) & ~3U;
}

static ext_dirent_t* entry_at(const ext_fs_t* fs, uint32_t off) {
    return (ext_dirent_t*)(fs->buf + off);
}

/* Load block lb of a directory into fs->buf and check every entry in it */
static int load(ext_inode_t* dir, uint32_t lb, uint64_t* pb) {
    ext_fs_t* fs = dir->fs;
    uint32_t run;
    int rc = ext_map(dir, lb, 1, pb, &run);
    if (rc != 0) return rc;
    if (*pb == 0) return ext_damaged(fs, "hole in a directory");
    rc = block_read(fs->dev, *pb * fs->bs, fs->buf, fs->bs);
    if (rc != 0) return rc;
    for (uint32_t off = 0; off < fs->bs;) {
        const ext_dirent_t* e = entry_at(fs, off);
        if (fs->bs - off < 8 || e->rec_len < 8 || e->rec_len % 4 != 0 || e->rec_len > fs->bs - off ||
            (e->ino != 0 && (e->name_len == 0 || entry_size(e->name_len) > e->rec_len ||
                             e->ino > fs->sb->inodes_count)))
            return ext_damaged(fs, "directory entry");
        if (e->ino != 0)
            for (uint32_t i = 0; i < e->name_len; i++)
                if (e->name[i] == '/' || e->name[i] == '\0') return ext_damaged(fs, "file name");
        off += e->rec_len;
    }
    if (fs->csum) { /* leaf blocks end with a fake entry that holds the checksum */
        const ext_dirent_t* tail = entry_at(fs, fs->bs - 12);
        if (tail->ino == 0 && tail->rec_len == 12 && tail->name_len == 0 && tail->type == 0xDE) {
            uint32_t have, gen = dir->raw.generation;
            memcpy(&have, fs->buf + fs->bs - 4, 4);
            uint32_t crc = ext_crc32c(ext_crc32c(fs->csum_seed, &dir->ino, 4), &gen, 4);
            if (ext_crc32c(crc, fs->buf, fs->bs - 12) != have) return ext_damaged(fs, "directory checksum");
        }
    }
    return 0;
}

int ext_dir_find(ext_inode_t* dir, const char* name, ext_slot_t* slot) {
    ext_fs_t* fs = dir->fs;
    uint32_t len = (uint32_t)strlen(name), blocks = dir->size / fs->bs;
    /* Begin where the last search ended: ls and rm look names up in the order of the directory */
    uint32_t lb = dir->find_hint < blocks ? dir->find_hint : 0;
    for (uint32_t i = 0; i < blocks; i++, lb = lb + 1 < blocks ? lb + 1 : 0) {
        int rc = load(dir, lb, &slot->pb);
        if (rc != 0) return rc;
        slot->prev = ~0U;
        slot->prev_len = 0;
        for (uint32_t off = 0; off < fs->bs;) {
            const ext_dirent_t* e = entry_at(fs, off);
            if (e->ino != 0 && e->name_len == len && memcmp(e->name, name, len) == 0) {
                slot->off = off;
                slot->rec_len = e->rec_len;
                slot->ino = e->ino;
                dir->find_hint = lb;
                return 0;
            }
            slot->prev = off;
            slot->prev_len = e->rec_len;
            off += e->rec_len;
        }
    }
    return -ENOENT;
}

static uint8_t type_code(const ext_fs_t* fs, uint32_t mode) {
    if (!(fs->sb->incompat & EXT_INCOMPAT_FILETYPE)) return 0;
    switch (mode & S_IFMT) {
        case S_IFREG:  return 1;
        case S_IFDIR:  return 2;
        case S_IFCHR:  return 3;
        case S_IFBLK:  return 4;
        case S_IFIFO:  return 5;
        case S_IFSOCK: return 6;
        case S_IFLNK:  return 7;
        default:       return 0;
    }
}

/* Before the first change: with the index flag still set, others would trust a stale index */
static int drop_index(ext_inode_t* dir) {
    if (!(dir->raw.flags & EXT_FL_INDEX)) return 0;
    dir->raw.flags &= ~EXT_FL_INDEX;
    int rc = ext_iwrite(dir);
    return rc != 0 ? rc : ext_barrier(dir->fs);
}

static int check_block(ext_fs_t* fs, uint64_t pb) {
    int rc = ext_is_metadata(fs, (uint32_t)pb, 1);
    return rc > 0 ? ext_damaged(fs, "directory uses metadata blocks") : rc;
}

/* The name must not exist yet. The inode it points to must be on the disk already. */
int ext_dir_add(ext_inode_t* dir, const char* name, uint32_t ino, uint32_t mode) {
    ext_fs_t* fs = dir->fs;
    uint32_t len = (uint32_t)strlen(name), need = entry_size(len);
    int rc = drop_index(dir);
    if (rc != 0) return rc;
    uint32_t blocks = dir->size / fs->bs;
    for (uint32_t lb = dir->space_hint; lb < blocks; lb++) {
        uint64_t pb;
        rc = load(dir, lb, &pb);
        if (rc != 0) return rc;
        for (uint32_t off = 0; off < fs->bs;) {
            ext_dirent_t* e = entry_at(fs, off);
            uint32_t rec_len = e->rec_len, used = e->ino ? entry_size(e->name_len) : 0;
            if (rec_len - used < need) {
                off += rec_len;
                continue;
            }
            rc = check_block(fs, pb);
            if (rc != 0) return rc;
            uint64_t base = pb * fs->bs;
            ext_dirent_t* n = entry_at(fs, off + used);
            n->ino = ino;
            n->rec_len = (uint16_t)(rec_len - used);
            n->name_len = (uint8_t)len;
            n->type = type_code(fs, mode);
            memcpy(n->name, name, len);
            /* Each last step is one small write that makes a complete entry visible */
            if (used) {
                rc = block_write(fs->dev, base + off + used, n, 8 + len);
                uint16_t shorter = (uint16_t)used;
                if (rc == 0) rc = block_write(fs->dev, base + off + 4, &shorter, 2);
            } else {
                rc = block_write(fs->dev, base + off + 4, (uint8_t*)n + 4, 4 + len);
                if (rc == 0) rc = block_write(fs->dev, base + off, n, 4);
            }
            if (rc != 0) return rc;
            dir->space_hint = lb;
            goto done;
        }
    }
    memset(fs->buf, 0, fs->bs);
    ext_dirent_t* n = entry_at(fs, 0);
    n->ino = ino;
    n->rec_len = (uint16_t)fs->bs;
    n->name_len = (uint8_t)len;
    n->type = type_code(fs, mode);
    memcpy(n->name, name, len);
    /* fs->buf is needed again for block tables, so the new block gets its own memory */
    uint8_t* copy = kmalloc(fs->bs);
    if (!copy) return -ENOMEM;
    memcpy(copy, fs->buf, fs->bs);
    rc = ext_append_block(dir, copy);
    kfree(copy);
    if (rc != 0) return rc;
    dir->space_hint = blocks;
done:
    ext_touch(dir, 1);
    return ext_iwrite(dir);
}

/* slot must come from ext_dir_find with no change to the directory since */
int ext_dir_remove(ext_inode_t* dir, const ext_slot_t* slot) {
    ext_fs_t* fs = dir->fs;
    int rc = drop_index(dir);
    if (rc == 0) rc = check_block(fs, slot->pb);
    if (rc != 0) return rc;
    uint64_t base = slot->pb * fs->bs;
    uint32_t none = 0;
    rc = block_write(fs->dev, base + slot->off, &none, 4);
    if (rc == 0 && slot->prev != ~0U) {
        uint16_t joined = (uint16_t)(slot->prev_len + slot->rec_len);
        rc = block_write(fs->dev, base + slot->prev + 4, &joined, 2);
    }
    if (rc != 0) return rc;
    dir->space_hint = 0;
    ext_touch(dir, 1);
    return ext_iwrite(dir);
}

/* Let an existing entry name another inode, in one step */
int ext_dir_point(ext_inode_t* dir, const ext_slot_t* slot, uint32_t ino, uint32_t mode) {
    ext_fs_t* fs = dir->fs;
    int rc = check_block(fs, slot->pb);
    if (rc != 0) return rc;
    uint8_t head[8];
    uint64_t at = slot->pb * fs->bs + slot->off;
    rc = block_read(fs->dev, at, head, 8);
    if (rc != 0) return rc;
    memcpy(head, &ino, 4);
    head[7] = type_code(fs, mode);
    rc = block_write(fs->dev, at, head, 8);
    if (rc != 0) return rc;
    ext_touch(dir, 1);
    return ext_iwrite(dir);
}

int ext_dir_is_empty(ext_inode_t* dir) {
    ext_fs_t* fs = dir->fs;
    for (uint32_t lb = 0; lb < dir->size / fs->bs; lb++) {
        uint64_t pb;
        int rc = load(dir, lb, &pb);
        if (rc != 0) return rc;
        for (uint32_t off = 0; off < fs->bs; off += entry_at(fs, off)->rec_len) {
            const ext_dirent_t* e = entry_at(fs, off);
            if (e->ino == 0 || (e->name[0] == '.' && (e->name_len == 1 || (e->name_len == 2 && e->name[1] == '.')))) continue;
            return 0;
        }
    }
    return 1;
}

/* The first block of a new directory */
int ext_dir_init(ext_inode_t* dir, uint32_t parent) {
    ext_fs_t* fs = dir->fs;
    uint8_t* block = kmalloc(fs->bs);
    if (!block) return -ENOMEM;
    memset(block, 0, fs->bs);
    ext_dirent_t* e = (ext_dirent_t*)block;
    e->ino = dir->ino;
    e->rec_len = 12;
    e->name_len = 1;
    e->type = type_code(fs, S_IFDIR);
    e->name[0] = '.';
    e = (ext_dirent_t*)(block + 12);
    e->ino = parent;
    e->rec_len = (uint16_t)(fs->bs - 12);
    e->name_len = 2;
    e->type = type_code(fs, S_IFDIR);
    e->name[0] = e->name[1] = '.';
    int rc = ext_append_block(dir, block);
    kfree(block);
    return rc;
}

/*
 * The first entry at byte position at or later, and the position after it. Positions stay
 * valid while entries are added and removed, so "rm -r" can delete while it reads.
 */
int ext_dir_next(ext_inode_t* dir, uint32_t at, struct dirent* out, uint32_t* next) {
    ext_fs_t* fs = dir->fs;
    while (at < dir->size) {
        uint32_t lb = at / fs->bs, want = at % fs->bs;
        uint64_t pb;
        int rc = load(dir, lb, &pb);
        if (rc != 0) return rc;
        for (uint32_t off = 0; off < fs->bs; off += entry_at(fs, off)->rec_len) {
            const ext_dirent_t* e = entry_at(fs, off);
            if (off < want || e->ino == 0) continue;
            uint32_t mode, size;
            out->d_ino = e->ino;
            memcpy(out->d_name, e->name, e->name_len);
            out->d_name[e->name_len] = '\0';
            *next = lb * fs->bs + off + e->rec_len;
            if (ext_peek(fs, e->ino, &mode, &size) != 0) mode = size = 0; /* list the name of a damaged file too */
            out->d_type = S_ISDIR(mode) ? 2 : 1;
            out->d_size = S_ISDIR(mode) ? 0 : size;
            dir->find_hint = lb;
            return 1;
        }
        if (lb == 0xFFFFFFFFU / fs->bs) break;
        at = (lb + 1) * fs->bs;
    }
    return 0;
}
