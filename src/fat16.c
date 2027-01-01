#include "fat16.h"
#include "bcache.h"
#include "kheap.h"
#include "vga.h"
#include "serial.h"
#include "rtc.h"
#include "kmutex.h"
#include "process.h"
#include "scheduler.h"
#include "vma.h"
#include <string.h>

#define FAT_ATTR_READONLY   0x01
#define FAT_ATTR_HIDDEN     0x02
#define FAT_ATTR_SYSTEM     0x04
#define FAT_ATTR_VOLUME_ID  0x08
#define FAT_ATTR_DIRECTORY  0x10
#define FAT_ATTR_ARCHIVE    0x20
#define FAT_ATTR_LFN        0x0F

typedef struct {
    uint8_t  jump[3];
    char     oem[8];
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  fats;
    uint16_t root_entries;
    uint16_t total_sectors_16;
    uint8_t  media;
    uint16_t sectors_per_fat;
    uint16_t sectors_per_track;
    uint16_t heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32;
} __attribute__((packed)) fat_bpb_t;

typedef struct {
    char     name[11];
    uint8_t  attr;
    uint8_t  nt_res;
    uint8_t  crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t lst_acc_date;
    uint16_t fst_clus_hi;
    uint16_t wrt_time;
    uint16_t wrt_date;
    uint16_t fst_clus_lo;
    uint32_t file_size;
} __attribute__((packed)) fat_dirent_t;
_Static_assert(sizeof(fat_dirent_t) == 32, "fat_dirent_t must be 32 bytes");

#define FAT_RUNS CONFIG_FAT_RUNS

#define FAT_LFN_LAST          0x40
#define FAT_LFN_SEQ_MASK      0x1F
#define FAT_LFN_MAX_ENTRIES   20
#define FAT_LFN_CHARS_PER_ENT 13

typedef struct {
    uint8_t  seq;          /* Sequence number: 1..31 | 0x40 (LAST_LFN) */
    uint16_t name1[5];     /* Characters 1-5 (UTF-16LE) */
    uint8_t  attr;         /* Always 0x0F (FAT_ATTR_LFN = READONLY|HIDDEN|SYSTEM|VOLUME_ID) */
    uint8_t  type;         /* Reserved, always 0x00 */
    uint8_t  checksum;     /* Checksum of the associated 8.3 alias */
    uint16_t name2[6];     /* Characters 6-11 (UTF-16LE) */
    uint16_t fst_clus_lo;  /* Reserved, always 0x0000 */
    uint16_t name3[2];     /* Characters 12-13 (UTF-16LE) */
} __attribute__((packed)) fat_lfn_entry_t;
_Static_assert(sizeof(fat_lfn_entry_t) == 32, "fat_lfn_entry_t must be 32 bytes");

static __attribute__((unused)) uint8_t fat_lfn_checksum(const char short_name[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + (uint8_t)short_name[i]);
    }
    return sum;
}

static __attribute__((unused)) void fat_lfn_extract_chars(const fat_lfn_entry_t* lfn, uint16_t out[13]) {
    for (int i = 0; i < 5; i++) out[i] = lfn->name1[i];
    for (int i = 0; i < 6; i++) out[5 + i] = lfn->name2[i];
    for (int i = 0; i < 2; i++) out[11 + i] = lfn->name3[i];
}

static __attribute__((unused)) void fat_lfn_set_chars(fat_lfn_entry_t* lfn, const uint16_t in[13]) {
    for (int i = 0; i < 5; i++) lfn->name1[i] = in[i];
    for (int i = 0; i < 6; i++) lfn->name2[i] = in[5 + i];
    for (int i = 0; i < 2; i++) lfn->name3[i] = in[11 + i];
}

static __attribute__((unused)) int fat_lfn_ucs2_to_utf8(const uint16_t* u16, int u16_len, char* out, int max_out) {
    int out_len = 0;
    for (int i = 0; i < u16_len; i++) {
        uint16_t ch = u16[i];
        if (ch == 0x0000 || ch == 0xFFFF) break;
        if (ch < 0x80) {
            if (out_len + 1 >= max_out) break;
            out[out_len++] = (char)ch;
        } else if (ch < 0x800) {
            if (out_len + 2 >= max_out) break;
            out[out_len++] = (char)(0xC0 | (ch >> 6));
            out[out_len++] = (char)(0x80 | (ch & 0x3F));
        } else {
            if (out_len + 3 >= max_out) break;
            out[out_len++] = (char)(0xE0 | (ch >> 12));
            out[out_len++] = (char)(0x80 | ((ch >> 6) & 0x3F));
            out[out_len++] = (char)(0x80 | (ch & 0x3F));
        }
    }
    out[out_len] = '\0';
    return out_len;
}

static __attribute__((unused)) int fat_lfn_utf8_to_ucs2(const char* utf8, uint16_t* out, int max_out) {
    int u16_len = 0;
    const uint8_t* p = (const uint8_t*)utf8;
    while (*p && u16_len < max_out) {
        if (*p < 0x80) {
            out[u16_len++] = *p++;
        } else if ((*p & 0xE0) == 0xC0) {
            uint16_t c = (*p++ & 0x1F) << 6;
            if (*p) c |= (*p++ & 0x3F);
            out[u16_len++] = c;
        } else if ((*p & 0xF0) == 0xE0) {
            uint16_t c = (*p++ & 0x0F) << 12;
            if (*p) c |= (*p++ & 0x3F) << 6;
            if (*p) c |= (*p++ & 0x3F);
            out[u16_len++] = c;
        } else {
            /* 4-byte surrogate or invalid: replace with '?' */
            p++;
            out[u16_len++] = '?';
        }
    }
    return u16_len;
}


typedef struct {
    uint32_t sectors_per_fat_32;
    uint16_t ext_flags;
    uint16_t fs_version;
    uint32_t root_cluster;
    uint16_t fs_info_sector;
    uint16_t backup_boot_sector;
    uint8_t  reserved[12];
} __attribute__((packed)) fat32_ebpb_t;

typedef struct {
    uint32_t first_cluster;
    uint32_t file_size;
    int is_dir;
    int is_root;
    uint32_t unlinked; /* 0, or a number that all who have the deleted file open share */

    /* Directory entry location on disk */
    uint32_t dir_sector;
    uint32_t dir_offset;

    /* Sequential cluster walk cursor cache (O(1) for multi-GB files & 5000+ entry dirs) */
    uint32_t cached_clus_idx;
    uint32_t cached_clus_num;
    /* Where the file is: runs of clusters that follow each other, for the first `mapped` clusters */
    uint32_t mapped;
    uint32_t n_runs;
    struct { uint32_t idx, cluster; } runs[FAT_RUNS];
} fat_node_t;

static kmutex_t fat_mutex;
static void fat_free_chain(uint32_t cluster);
static const struct fs_ops fat16_ops;

static fat_bpb_t bpb;
static fat32_ebpb_t bpb32;
static int is_fat32 = 0;
static uint32_t fat_sectors_per_fat = 0;
static uint32_t fat_start_lba;
static uint32_t root_dir_start_lba;
static uint32_t root_dir_sectors;
static uint32_t data_start_lba;
static uint32_t total_data_clusters;
static uint32_t fat32_root_cluster = 2;
static uint16_t fat32_fsinfo_sector = 0;
static uint32_t fsinfo_free_count = 0xFFFFFFFFU;
static int fsinfo_dirty = 0;
static fat_node_t fat16_root_node;

static inline uint32_t fat_eoc_min(void) { return is_fat32 ? 0x0FFFFFF8U : 0xFFF8U; }
static inline uint32_t fat_eoc_val(void) { return is_fat32 ? 0x0FFFFFFFU : 0xFFFFU; }
static inline int fat_is_fixed_root(const fat_node_t* dir) { return dir->is_root && !is_fat32; }
static inline uint32_t dirent_get_cluster(const fat_dirent_t* e) {
    return is_fat32 ? ((((uint32_t)e->fst_clus_hi << 16) | (uint32_t)e->fst_clus_lo) & 0x0FFFFFFFU)
                    : (uint32_t)e->fst_clus_lo;
}
static inline void dirent_set_cluster(fat_dirent_t* e, uint32_t clus) {
    e->fst_clus_lo = (uint16_t)(clus & 0xFFFFU);
    e->fst_clus_hi = is_fat32 ? (uint16_t)((clus >> 16) & 0x0FFFU) : 0;
}
static inline void fat_node_invalidate_cursor(fat_node_t* fn) {
    if (fn) {
        fn->cached_clus_idx = 0;
        fn->cached_clus_num = 0;
        fn->mapped = fn->n_runs = 0;
    }
}

static inline uint32_t fat16_slot_ino(uint32_t dir_sector, uint32_t dir_offset, int is_root) {
    if (is_root || dir_sector == 0) return 2;
    return (dir_sector << 4) | ((dir_offset >> 5) & 0x0FU);
}

static fat_node_t* alloc_fat_node(void) {
    fat_node_t* n = (fat_node_t*) kmalloc(sizeof(fat_node_t));
    if (!n) return 0;
    n->first_cluster = 0;
    n->file_size = 0;
    n->is_dir = 0;
    n->is_root = 0;
    n->unlinked = 0;
    n->dir_sector = 0;
    n->dir_offset = 0;
    fat_node_invalidate_cursor(n);
    return n;
}

/* An unlinked file can be open through several vnodes: the last one frees the clusters */
struct fat_shared_match {
    uint32_t cluster;
    int found;
};

static void fat_shared_cb(vnode_t* vn, void* arg) {
    struct fat_shared_match* m = (struct fat_shared_match*) arg;
    fat_node_t* fn = (fat_node_t*) vn->fs_data;
    if (vn->ops == &fat16_ops && fn && fn->unlinked && fn->first_cluster == m->cluster) m->found = 1;
}

static int fat16_cleanup(vnode_t* node) {
    if (node && node->fs_data && node->fs_data != &fat16_root_node) {
        fat_node_t* fnode = (fat_node_t*) node->fs_data;
        if (fnode->unlinked && fnode->first_cluster) {
            kmutex_lock(&fat_mutex);
            struct fat_shared_match m = { fnode->first_cluster, 0 };
            vfs_for_each_vnode(fat_shared_cb, &m);
            if (!m.found) fat_free_chain(fnode->first_cluster);
            fnode->first_cluster = 0;
            kmutex_unlock(&fat_mutex);
        }
        kfree(node->fs_data);
        node->fs_data = 0;
    }
    return 0;
}

static uint32_t cluster_to_lba(uint32_t cluster) {
    if (cluster < 2) return 0;
    return data_start_lba + (uint32_t)((uint64_t)(cluster - 2) * (uint64_t)bpb.sectors_per_cluster);
}

static uint32_t fat_get_entry(uint32_t cluster) {
    if (cluster < 2 || cluster >= total_data_clusters + 2) return fat_eoc_val();
    uint64_t fat_offset = is_fat32 ? ((uint64_t)cluster * 4ULL) : ((uint64_t)cluster * 2ULL);
    uint32_t sector = fat_start_lba + (uint32_t)(fat_offset / 512ULL);
    uint32_t offset = (uint32_t)(fat_offset % 512ULL);

    uint32_t word;
    if (bcache_read_word(sector, offset & ~3U, &word) != 0) return fat_eoc_val();
    if (is_fat32) return word & 0x0FFFFFFFU;
    return (word >> ((offset & 2U) * 8U)) & 0xFFFFU;
}

static void fat_set_entry(uint32_t cluster, uint32_t val) {
    if (cluster < 2 || cluster >= total_data_clusters + 2) return;
    uint64_t fat_offset = is_fat32 ? ((uint64_t)cluster * 4ULL) : ((uint64_t)cluster * 2ULL);
    uint32_t sector = fat_start_lba + (uint32_t)(fat_offset / 512ULL);
    uint32_t offset = (uint32_t)(fat_offset % 512ULL);

    uint8_t buf[512];
    if (bcache_read(sector, buf) == 0) {
        if (is_fat32) {
            uint32_t old = *(uint32_t*)&buf[offset];
            *(uint32_t*)&buf[offset] = (old & 0xF0000000U) | (val & 0x0FFFFFFFU);
        } else {
            *(uint16_t*)&buf[offset] = (uint16_t)(val & 0xFFFFU);
        }
        bcache_write(sector, buf);
        for (uint8_t f = 1; f < bpb.fats; f++) {
            bcache_write(sector + (uint32_t)f * fat_sectors_per_fat, buf);
        }
    }
}

static uint32_t last_alloc_cluster = 2;

void fat16_sync_fsinfo(void) {
    if (!is_fat32 || !fat32_fsinfo_sector || !fsinfo_dirty) return;
    uint8_t buf[512];
    if (bcache_read(fat32_fsinfo_sector, buf) == 0) {
        if (*(uint32_t*)&buf[0] == 0x41615252U &&
            *(uint32_t*)&buf[484] == 0x61417272U &&
            *(uint32_t*)&buf[508] == 0xAA550000U) {
            *(uint32_t*)&buf[488] = fsinfo_free_count;
            *(uint32_t*)&buf[492] = last_alloc_cluster;
            bcache_write(fat32_fsinfo_sector, buf);
            fsinfo_dirty = 0;
        }
    }
}

static uint32_t fat_alloc_cluster(void) {
    uint32_t max_clus = total_data_clusters + 2;
    uint32_t start = last_alloc_cluster;
    if (start < 2 || start >= max_clus) start = 2;

    uint32_t entries_per_sec = is_fat32 ? 128U : 256U;
    uint32_t total_fat_secs = (max_clus + entries_per_sec - 1U) / entries_per_sec;
    uint32_t start_sec = start / entries_per_sec;
    uint32_t start_ent = start % entries_per_sec;
    uint32_t eoc = fat_eoc_val();
    uint8_t buf[512];

    for (uint32_t pass = 0; pass <= total_fat_secs; pass++) {
        uint32_t sec_idx = (start_sec + pass) % total_fat_secs;
        uint32_t first_e = (pass == 0) ? start_ent : 0U;
        uint32_t end_e = (pass == total_fat_secs) ? start_ent : entries_per_sec;
        if (first_e >= end_e) continue;

        uint32_t lba = fat_start_lba + sec_idx;
        if (bcache_read(lba, buf) != 0) return 0;

        for (uint32_t e = first_e; e < end_e; e++) {
            uint32_t clus = sec_idx * entries_per_sec + e;
            if (clus < 2 || clus >= max_clus) continue;
            uint32_t val = is_fat32 ? (((uint32_t*)buf)[e] & 0x0FFFFFFFU) : (uint32_t)((uint16_t*)buf)[e];
            if (val == 0) {
                if (is_fat32) {
                    ((uint32_t*)buf)[e] = (((uint32_t*)buf)[e] & 0xF0000000U) | (eoc & 0x0FFFFFFFU);
                } else {
                    ((uint16_t*)buf)[e] = (uint16_t)eoc;
                }
                bcache_write(lba, buf);
                for (uint8_t f = 1; f < bpb.fats; f++) {
                    bcache_write(lba + (uint32_t)f * fat_sectors_per_fat, buf);
                }
                last_alloc_cluster = (clus + 1 < max_clus) ? (clus + 1) : 2;
                if (is_fat32) {
                    if (fsinfo_free_count != 0xFFFFFFFFU && fsinfo_free_count > 0) fsinfo_free_count--;
                    fsinfo_dirty = 1;
                }
                return clus;
            }
        }
    }
    return 0; /* No space */
}

static void fat_free_chain(uint32_t cluster) {
    uint32_t eoc_min = fat_eoc_min();
    uint32_t max_clus = total_data_clusters + 2;
    while (cluster >= 2 && cluster < eoc_min && cluster < max_clus) {
        uint32_t next = fat_get_entry(cluster);
        fat_set_entry(cluster, 0);
        if (is_fat32) {
            if (fsinfo_free_count != 0xFFFFFFFFU) fsinfo_free_count++;
            if (cluster < last_alloc_cluster) last_alloc_cluster = cluster;
            fsinfo_dirty = 1;
        }
        cluster = next;
    }
}

static void map_note(fat_node_t* fn, uint32_t idx, uint32_t cluster) {
    if (idx != fn->mapped || cluster < 2 || cluster >= fat_eoc_min()) return;
    const uint32_t n = fn->n_runs;
    if (n && cluster == fn->runs[n - 1].cluster + (idx - fn->runs[n - 1].idx)) {
        fn->mapped++;
    } else if (n < FAT_RUNS) {
        fn->runs[n].idx = idx;
        fn->runs[n].cluster = cluster;
        fn->n_runs++;
        fn->mapped++;
    }
}

static uint32_t map_find(const fat_node_t* fn, uint32_t idx) {
    if (idx >= fn->mapped) return 0;
    uint32_t i = fn->n_runs - 1;
    while (fn->runs[i].idx > idx) i--;
    return fn->runs[i].cluster + (idx - fn->runs[i].idx);
}

/* What follows cluster number `idx` of a file, which is `cluster` */
static uint32_t fat_next(fat_node_t* fn, uint32_t idx, uint32_t cluster) {
    uint32_t next = map_find(fn, idx + 1);
    if (next) return next;
    next = fat_get_entry(cluster);
    map_note(fn, idx + 1, next);
    return next;
}

static uint32_t fat_walk_cluster(fat_node_t* fnode, uint32_t target_idx) {
    uint32_t eoc_min = fat_eoc_min();
    uint32_t curr = fnode->first_cluster;
    uint32_t cur_idx = 0;

    map_note(fnode, 0, curr);
    if (target_idx < fnode->mapped) {
        curr = map_find(fnode, target_idx);
        cur_idx = target_idx;
    } else if (fnode->cached_clus_num >= 2 && fnode->cached_clus_num < eoc_min && target_idx >= fnode->cached_clus_idx &&
               fnode->cached_clus_idx >= fnode->mapped) {
        curr = fnode->cached_clus_num;
        cur_idx = fnode->cached_clus_idx;
    } else if (fnode->mapped) {
        cur_idx = fnode->mapped - 1;
        curr = map_find(fnode, cur_idx);
    }

    while (cur_idx < target_idx) {
        if (curr < 2 || curr >= eoc_min) return eoc_min;
        curr = fat_next(fnode, cur_idx, curr);
        cur_idx++;
    }

    if (curr >= 2 && curr < eoc_min) {
        fnode->cached_clus_idx = target_idx;
        fnode->cached_clus_num = curr;
    }
    return curr;
}

static char to_upper(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - 'a' + 'A');
    return c;
}

static void to_dos_name(const char* src, char* dst) {
    for (int i = 0; i < 11; i++) dst[i] = ' ';

    if (src[0] == '.' && src[1] == '\0') {
        dst[0] = '.';
        return;
    }
    if (src[0] == '.' && src[1] == '.' && src[2] == '\0') {
        dst[0] = '.'; dst[1] = '.';
        return;
    }

    int i = 0, j = 0;
    while (src[i] && src[i] != '.' && j < 8) {
        dst[j++] = to_upper(src[i++]);
    }
    while (src[i] && src[i] != '.') i++;
    if (src[i] == '.') {
        i++;
        j = 8;
        while (src[i] && j < 11) {
            dst[j++] = to_upper(src[i++]);
        }
    }
}

static char to_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

static void from_dos_name(const char* src, char* dst) {
    int len = 0;
    for (int i = 0; i < 8; i++) {
        if (src[i] == ' ') break;
        dst[len++] = to_lower(src[i]);
    }
    int has_ext = 0;
    for (int i = 8; i < 11; i++) {
        if (src[i] != ' ') { has_ext = 1; break; }
    }
    if (has_ext) {
        dst[len++] = '.';
        for (int i = 8; i < 11; i++) {
            if (src[i] == ' ') break;
            dst[len++] = to_lower(src[i]);
        }
    }
    dst[len] = '\0';
}

static int dos_name_eq(const char* a, const char* b) {
    for (int i = 0; i < 11; i++) {
        if (to_upper(a[i]) != to_upper(b[i])) return 0;
    }
    return 1;
}

static int strcasecmp_ascii(const char* a, const char* b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return (int)((unsigned char)ca - (unsigned char)cb);
        a++; b++;
    }
    char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
    char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
    return (int)((unsigned char)ca - (unsigned char)cb);
}

typedef struct {
    uint16_t chars[260];
    uint8_t  checksum;
    int      expected_seq;
    int      is_valid;
    uint32_t start_sec;
    uint32_t start_off;
    uint32_t slots;
} fat_lfn_accum_t;

static void lfn_accum_reset(fat_lfn_accum_t* acc) {
    acc->is_valid = 0;
    acc->expected_seq = 0;
    acc->checksum = 0;
    acc->slots = 0;
    acc->start_sec = 0;
    acc->start_off = 0;
}

static void lfn_accum_feed(fat_lfn_accum_t* acc, const fat_dirent_t* e, uint32_t sec, uint32_t off) {
    if ((e->attr & FAT_ATTR_LFN) != FAT_ATTR_LFN) return;
    const fat_lfn_entry_t* lfn = (const fat_lfn_entry_t*) e;
    if (lfn->seq & FAT_LFN_LAST) {
        int seq = lfn->seq & FAT_LFN_SEQ_MASK;
        if (seq > 0 && seq <= FAT_LFN_MAX_ENTRIES) {
            acc->is_valid = 1;
            acc->slots = seq;
            acc->checksum = lfn->checksum;
            acc->expected_seq = seq;
            acc->start_sec = sec;
            acc->start_off = off;
            for (int i = 0; i < seq * FAT_LFN_CHARS_PER_ENT; i++) {
                acc->chars[i] = 0xFFFF;
            }
            fat_lfn_extract_chars(lfn, &acc->chars[(seq - 1) * FAT_LFN_CHARS_PER_ENT]);
            acc->expected_seq--;
        } else {
            lfn_accum_reset(acc);
        }
    } else if (acc->is_valid) {
        int seq = lfn->seq & FAT_LFN_SEQ_MASK;
        if (seq == acc->expected_seq && lfn->checksum == acc->checksum) {
            fat_lfn_extract_chars(lfn, &acc->chars[(seq - 1) * FAT_LFN_CHARS_PER_ENT]);
            acc->expected_seq--;
        } else {
            lfn_accum_reset(acc);
        }
    }
}

static int lfn_accum_get_name(fat_lfn_accum_t* acc, const fat_dirent_t* short_e, char* out_name, int max_name) {
    if (acc->is_valid && acc->expected_seq == 0 && acc->checksum == fat_lfn_checksum(short_e->name)) {
        fat_lfn_ucs2_to_utf8(acc->chars, acc->slots * FAT_LFN_CHARS_PER_ENT, out_name, max_name);
        return 1;
    }
    return 0;
}

/* The sector a directory scan is in, so that it is fetched once and not for each of its 16
 * entries. Only for use under one hold of fat_mutex, by code that does not write to entries it
 * reads again. */
typedef struct {
    uint32_t sector; /* 0: none yet, sector 0 is never part of a directory */
    uint8_t  buf[512];
} dir_scan_t;

static int scan_dir_entry(fat_node_t* dir, uint32_t entry_idx, dir_scan_t* scan, fat_dirent_t* out,
                          uint32_t* out_sec, uint32_t* out_off) {
    uint32_t sector, offset;

    if (fat_is_fixed_root(dir)) {
        if (entry_idx >= bpb.root_entries) return 0;
        uint32_t byte_off = entry_idx * 32;
        sector = root_dir_start_lba + (byte_off / 512);
        offset = byte_off % 512;
    } else {
        uint32_t bytes_per_cluster = bpb.sectors_per_cluster * 512;
        uint32_t entries_per_cluster = bytes_per_cluster / 32;
        uint32_t cluster_idx = entry_idx / entries_per_cluster;
        uint32_t entry_in_cluster = entry_idx % entries_per_cluster;

        uint32_t curr = fat_walk_cluster(dir, cluster_idx);
        if (curr < 2 || curr >= fat_eoc_min()) return 0;

        uint32_t byte_off = entry_in_cluster * 32;
        sector = cluster_to_lba(curr) + (byte_off / 512);
        offset = byte_off % 512;
    }

    if (scan->sector != sector) {
        scan->sector = 0;
        if (bcache_read(sector, scan->buf) != 0) return 0;
        scan->sector = sector;
    }
    *out = *(fat_dirent_t*)&scan->buf[offset];
    if (out_sec) *out_sec = sector;
    if (out_off) *out_off = offset;
    return 1;
}

static int read_dir_entry(fat_node_t* dir, uint32_t entry_idx, fat_dirent_t* out, uint32_t* out_sec, uint32_t* out_off) {
    dir_scan_t scan;
    scan.sector = 0;
    return scan_dir_entry(dir, entry_idx, &scan, out, out_sec, out_off);
}

static int write_dir_entry(uint32_t sector, uint32_t offset, const fat_dirent_t* in) {
    uint8_t buf[512];
    if (bcache_read(sector, buf) != 0) return -1;
    *(fat_dirent_t*)&buf[offset] = *in;
    return bcache_write(sector, buf);
}

static int find_entry_in_dir(fat_node_t* dir, const char* name_83, fat_dirent_t* out, uint32_t* out_sec, uint32_t* out_off) {
    uint32_t idx = 0;
    fat_dirent_t e;
    uint32_t sec, off;
    dir_scan_t scan;
    scan.sector = 0;

    while (scan_dir_entry(dir, idx++, &scan, &e, &sec, &off)) {
        if ((uint8_t)e.name[0] == 0x00) break; /* End of directory */
        if ((uint8_t)e.name[0] == 0xE5) continue; /* Deleted entry */
        if ((e.attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) continue; /* Skip LFN */
        if (e.attr & FAT_ATTR_VOLUME_ID) continue; /* Skip volume ID */

        if (dos_name_eq(e.name, name_83)) {
            if (out) *out = e;
            if (out_sec) *out_sec = sec;
            if (out_off) *out_off = off;
            return 1;
        }
    }
    return 0;
}

static __attribute__((unused)) int fat16_needs_lfn(const char* name) {
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
        return 0;
    }
    int dot_count = 0;
    int base_len = 0;
    int ext_len = 0;
    int after_dot = 0;

    for (int i = 0; name[i]; i++) {
        char c = name[i];
        if ((uint8_t)c >= 0x80) return 1; /* non-ASCII UTF-8 requires LFN */
        if (c == '.') {
            dot_count++;
            after_dot = 1;
            continue;
        }
        if (c >= 'a' && c <= 'z') return 1; /* lowercase requires LFN */
        if (c == ' ' || c == '+' || c == ',' || c == ';' || c == '=' || c == '[' || c == ']') {
            return 1; /* spaces or invalid 8.3 chars */
        }
        if (!after_dot) {
            base_len++;
        } else {
            ext_len++;
        }
    }

    if (dot_count > 1 || base_len > 8 || ext_len > 3 || base_len == 0) {
        return 1;
    }
    return 0;
}

static int fat_strlen(const char* s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int fat_strcmp(const char* s1, const char* s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

static int is_valid_83_char(char c) {
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= 'a' && c <= 'z') return 1;
    if (c >= '0' && c <= '9') return 1;
    if (c == '_' || c == '-' || c == '$' || c == '%' || c == '\'' || c == '@' ||
        c == '^' || c == '`' || c == '!' || c == '#' || c == '(' || c == ')' ||
        c == '{' || c == '}' || c == '~') return 1;
    return 0;
}

static int is_valid_83_name(const char* name) {
    if (!name || !*name) return 0;
    if (fat_strcmp(name, ".") == 0 || fat_strcmp(name, "..") == 0) return 1;
    int dot_count = 0;
    int base_len = 0;
    int ext_len = 0;
    int after_dot = 0;
    for (int i = 0; name[i]; i++) {
        char c = name[i];
        if ((uint8_t)c >= 0x80) return 0;
        if (c == '.') {
            dot_count++;
            after_dot = 1;
            continue;
        }
        if (!is_valid_83_char(c)) return 0;
        if (!after_dot) base_len++;
        else ext_len++;
    }
    if (dot_count > 1 || base_len == 0 || base_len > 8 || ext_len > 3) return 0;
    return 1;
}

static int fat16_validate_name(const char* name) {
    if (!name || !*name) return -EINVAL;
    int len = fat_strlen(name);
    if (len > NAME_MAX) return -ENAMETOOLONG;
    if (fat_strcmp(name, ".") == 0 || fat_strcmp(name, "..") == 0) return 0;
    if (name[len - 1] == ' ' || name[len - 1] == '.') {
        return -EINVAL;
    }
    return 0;
}

static __attribute__((unused)) int fat16_generate_short_alias(fat_node_t* dir, const char* name, char out_83[11]) {
    /* If it doesn't need LFN, standard to_dos_name is sufficient */
    if (!fat16_needs_lfn(name)) {
        to_dos_name(name, out_83);
        return 0;
    }

    char clean_base[16];
    char clean_ext[4];
    int cb_len = 0;
    int ce_len = 0;

    /* Find last dot for extension */
    int last_dot = -1;
    for (int i = 0; name[i]; i++) {
        if (name[i] == '.') last_dot = i;
    }

    /* Extract clean base */
    int end_base = (last_dot >= 0) ? last_dot : fat_strlen(name);
    for (int i = 0; i < end_base && cb_len < 8; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (is_valid_83_char(c) && c != '.') {
            clean_base[cb_len++] = c;
        }
    }
    if (cb_len == 0) clean_base[cb_len++] = '_';

    /* Extract clean ext */
    if (last_dot >= 0) {
        for (int i = last_dot + 1; name[i] && ce_len < 3; i++) {
            char c = name[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            if (is_valid_83_char(c) && c != '.') {
                clean_ext[ce_len++] = c;
            }
        }
    }

    /* NAME~1 to NAME~99, then two letters and a hash of the whole name, as other systems do: with
     * many similar names, counting on would search the directory again and again */
    uint32_t hash = 2166136261U;
    for (int i = 0; name[i]; i++) hash = (hash ^ (uint8_t)name[i]) * 16777619U;
    for (int round = 0; round < 1000; round++) {
        char base[8];
        int base_len = 0;
        for (; base_len < cb_len && base_len < (round ? 2 : 6); base_len++) base[base_len] = clean_base[base_len];
        uint32_t h = (hash ^ (hash >> 16)) + (uint32_t)round;
        for (int k = 0; round && k < 4; k++) base[base_len++] = "0123456789ABCDEF"[(h >> (12 - 4 * k)) & 15];
        for (int num = 1; num <= (round ? 9 : 99); num++) {
            char candidate[11];
            for (int k = 0; k < 11; k++) candidate[k] = ' ';
            int at = num > 9 && base_len > 5 ? 5 : base_len;
            for (int k = 0; k < at; k++) candidate[k] = base[k];
            candidate[at++] = '~';
            if (num > 9) candidate[at++] = (char)('0' + num / 10);
            candidate[at] = (char)('0' + num % 10);
            for (int k = 0; k < ce_len; k++) candidate[8 + k] = clean_ext[k];
            if (!find_entry_in_dir(dir, candidate, 0, 0, 0)) {
                for (int k = 0; k < 11; k++) out_83[k] = candidate[k];
                return 0;
            }
        }
    }

    return -EEXIST;
}

static int find_entry_in_dir_lfn(fat_node_t* dir, const char* name, fat_dirent_t* out,
                                 uint32_t* out_sec, uint32_t* out_off,
                                 uint32_t* out_short_idx, uint32_t* out_lfn_slots) {
    uint32_t idx = 0;
    fat_dirent_t e;
    uint32_t sec, off;
    fat_lfn_accum_t* acc = (fat_lfn_accum_t*) kmalloc(sizeof(fat_lfn_accum_t));
    if (!acc) return 0;
    lfn_accum_reset(acc);

    int can_be_83 = is_valid_83_name(name);
    char name_83[11];
    if (can_be_83) to_dos_name(name, name_83);

    dir_scan_t scan;
    scan.sector = 0;
    while (scan_dir_entry(dir, idx++, &scan, &e, &sec, &off)) {
        if ((uint8_t)e.name[0] == 0x00) break;
        if ((uint8_t)e.name[0] == 0xE5) { lfn_accum_reset(acc); continue; }
        if ((e.attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) {
            lfn_accum_feed(acc, &e, sec, off);
            continue;
        }
        if (e.attr & FAT_ATTR_VOLUME_ID) { lfn_accum_reset(acc); continue; }

        char lfn_name[NAME_MAX + 1];
        int has_lfn = lfn_accum_get_name(acc, &e, lfn_name, sizeof(lfn_name));
        uint32_t lfn_slots = acc->slots;

        int match = 0;
        if (has_lfn && strcasecmp_ascii(name, lfn_name) == 0) {
            match = 1;
        } else if (can_be_83 && dos_name_eq(e.name, name_83)) {
            match = 1;
        }

        if (match) {
            if (out) *out = e;
            if (out_sec) *out_sec = sec;
            if (out_off) *out_off = off;
            if (out_short_idx) *out_short_idx = idx - 1;
            if (out_lfn_slots) *out_lfn_slots = has_lfn ? lfn_slots : 0;
            kfree(acc);
            return 1;
        }
        lfn_accum_reset(acc);
    }
    kfree(acc);
    return 0;
}

static int delete_entry_and_lfn(fat_node_t* dir, uint32_t short_idx, int lfn_slots) {
    for (int i = 0; i <= lfn_slots; i++) {
        uint32_t target_idx = short_idx - (lfn_slots - i);
        fat_dirent_t de;
        uint32_t s, o;
        if (read_dir_entry(dir, target_idx, &de, &s, &o)) {
            de.name[0] = (char)0xE5;
            write_dir_entry(s, o, &de);
        }
    }
    return 0;
}

static __attribute__((unused)) int alloc_entry_in_dir(fat_node_t* dir, uint32_t* out_sec, uint32_t* out_off) {
    uint32_t idx = 0;
    fat_dirent_t e;
    uint32_t sec, off;

    while (read_dir_entry(dir, idx++, &e, &sec, &off)) {
        if ((uint8_t)e.name[0] == 0x00 || (uint8_t)e.name[0] == 0xE5) {
            *out_sec = sec;
            *out_off = off;
            return 0;
        }
    }

    /* If not fixed FAT16 root, extend directory (including FAT32 root) with a new cluster */
    if (!fat_is_fixed_root(dir)) {
        uint32_t eoc_min = fat_eoc_min();
        uint32_t last_clus = (dir->cached_clus_num >= 2 && dir->cached_clus_num < eoc_min)
                             ? dir->cached_clus_num : dir->first_cluster;
        while (1) {
            uint32_t nxt = fat_get_entry(last_clus);
            if (nxt < 2 || nxt >= eoc_min) break;
            last_clus = nxt;
        }
        uint32_t new_clus = fat_alloc_cluster();
        if (new_clus == 0) return -ENOSPC;
        fat_set_entry(last_clus, new_clus);

        uint32_t clba = cluster_to_lba(new_clus);
        uint8_t zbuf[512];
        for (int i = 0; i < 512; i++) zbuf[i] = 0;
        for (uint32_t s = 0; s < bpb.sectors_per_cluster; s++) {
            bcache_write(clba + s, zbuf);
        }

        *out_sec = clba;
        *out_off = 0;
        return 0;
    }

    return -ENOSPC; /* Root directory full */
}

static int write_dir_entry_at_idx(fat_node_t* dir, uint32_t idx, const void* in_32) {
    fat_dirent_t dummy;
    uint32_t sec, off;
    if (!read_dir_entry(dir, idx, &dummy, &sec, &off)) {
        return -EIO;
    }
    return write_dir_entry(sec, off, (const fat_dirent_t*)in_32);
}

static int alloc_contiguous_entries_in_dir(fat_node_t* dir, int count, uint32_t* out_start_idx) {
    uint32_t idx = 0;
    fat_dirent_t e;
    uint32_t sec, off;
    int run = 0;
    uint32_t run_start = 0;
    dir_scan_t scan;
    scan.sector = 0;

    for (;;) {
        if (!scan_dir_entry(dir, idx, &scan, &e, &sec, &off)) {
            if (fat_is_fixed_root(dir)) {
                return -ENOSPC;
            }
            uint32_t eoc_min = fat_eoc_min();
            uint32_t last_clus = (dir->cached_clus_num >= 2 && dir->cached_clus_num < eoc_min)
                                 ? dir->cached_clus_num : dir->first_cluster;
            while (1) {
                uint32_t nxt = fat_get_entry(last_clus);
                if (nxt < 2 || nxt >= eoc_min) break;
                last_clus = nxt;
            }
            uint32_t new_clus = fat_alloc_cluster();
            if (new_clus == 0) return -ENOSPC;
            fat_set_entry(last_clus, new_clus);

            uint32_t clba = cluster_to_lba(new_clus);
            uint8_t zbuf[512];
            for (int i = 0; i < 512; i++) zbuf[i] = 0;
            for (uint32_t s = 0; s < bpb.sectors_per_cluster; s++) {
                bcache_write(clba + s, zbuf);
            }
            continue;
        }

        if ((uint8_t)e.name[0] == 0x00 || (uint8_t)e.name[0] == 0xE5) {
            if (run == 0) {
                run_start = idx;
            }
            run++;
            if (run == count) {
                *out_start_idx = run_start;
                return 0;
            }
        } else {
            run = 0;
        }
        idx++;
    }
}

static int write_lfn_set(fat_node_t* dir, const char* name, const char short_83[11],
                          const fat_dirent_t* short_e, uint32_t* out_sec, uint32_t* out_off) {
    int needs_lfn = fat16_needs_lfn(name);
    int num_lfn = 0;
    uint16_t* u16_name = 0;
    int u16_len = 0;

    if (needs_lfn) {
        u16_name = (uint16_t*) kmalloc(260 * sizeof(uint16_t));
        if (!u16_name) return -ENOMEM;
        u16_len = fat_lfn_utf8_to_ucs2(name, u16_name, 256);
        num_lfn = (u16_len + FAT_LFN_CHARS_PER_ENT - 1) / FAT_LFN_CHARS_PER_ENT;
    }
    int total_slots = num_lfn + 1;

    uint32_t start_idx = 0;
    int err = alloc_contiguous_entries_in_dir(dir, total_slots, &start_idx);
    if (err != 0) {
        if (u16_name) kfree(u16_name);
        return err;
    }

    uint8_t chk = fat_lfn_checksum(short_83);

    for (int seq = num_lfn; seq >= 1; seq--) {
        fat_lfn_entry_t lfn;
        lfn.seq = (uint8_t)seq;
        if (seq == num_lfn) lfn.seq |= FAT_LFN_LAST;
        lfn.attr = FAT_ATTR_LFN;
        lfn.type = 0;
        lfn.checksum = chk;
        lfn.fst_clus_lo = 0;

        uint16_t chars[13];
        int char_start = (seq - 1) * FAT_LFN_CHARS_PER_ENT;
        int nul_placed = 0;
        for (int i = 0; i < 13; i++) {
            int char_pos = char_start + i;
            if (char_pos < u16_len) {
                chars[i] = u16_name[char_pos];
            } else if (!nul_placed) {
                chars[i] = 0x0000;
                nul_placed = 1;
            } else {
                chars[i] = 0xFFFF;
            }
        }
        fat_lfn_set_chars(&lfn, chars);
        uint32_t slot_idx = start_idx + (num_lfn - seq);
        write_dir_entry_at_idx(dir, slot_idx, &lfn);
    }

    uint32_t short_slot_idx = start_idx + num_lfn;
    fat_dirent_t dummy;
    uint32_t sec, off;
    read_dir_entry(dir, short_slot_idx, &dummy, &sec, &off);
    write_dir_entry(sec, off, short_e);

    if (out_sec) *out_sec = sec;
    if (out_off) *out_off = off;
    if (u16_name) kfree(u16_name);
    return 0;
}

/* Forward declarations of fs_ops */
static const struct fs_ops fat16_ops;

static int fat16_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    fat_node_t* dnode = (fat_node_t*) dir->fs_data;
    fat_dirent_t e;
    uint32_t sec, off;

    int v = fat16_validate_name(name);
    if (v != 0) return (v == -EINVAL) ? -ENOENT : v;

    if (!find_entry_in_dir_lfn(dnode, name, &e, &sec, &off, 0, 0)) {
        return -ENOENT;
    }

    fat_node_t* fnode = alloc_fat_node();
    if (!fnode) return -ENOMEM;

    fnode->first_cluster = dirent_get_cluster(&e);
    fnode->file_size = e.file_size;
    fnode->is_dir = (e.attr & FAT_ATTR_DIRECTORY) ? 1 : 0;
    fnode->is_root = 0;
    fnode->dir_sector = sec;
    fnode->dir_offset = off;

    vnode_t* vn = vnode_alloc(fnode->is_dir ? VNODE_DIR : VNODE_FILE, &fat16_ops, fnode);
    if (!vn) {
        kfree(fnode);
        return -ENOMEM;
    }
    vn->size = fnode->file_size;
    *out = vn;
    return 0;
}

static int fat16_read(vnode_t* node, uint32_t offset, uint8_t* buf, uint32_t count) {
    fat_node_t* fnode = (fat_node_t*) node->fs_data;
    if (!fnode) return -EIO;
    if (offset >= node->size) return 0;
    if ((uint64_t)offset + (uint64_t)count > (uint64_t)node->size) count = node->size - offset;
    if (count == 0) return 0;

    uint32_t spc = bpb.sectors_per_cluster;
    uint32_t bytes_per_cluster = spc * 512;
    uint32_t cluster_idx = offset / bytes_per_cluster;
    uint32_t cluster_off = offset % bytes_per_cluster;
    uint32_t eoc_min = fat_eoc_min();

    uint32_t curr = fat_walk_cluster(fnode, cluster_idx);
    if (curr < 2 || curr >= eoc_min) return 0;

    process_t* me = scheduler_current();
    uint32_t done = 0;
    while (done < count && curr >= 2 && curr < eoc_min) {
        /* Killed, or out of memory for the buffer: do not finish a long read first */
        if (done && me && (me->sig_pending & sigmask(SIGKILL))) break;

        uint32_t sec_in_clus = cluster_off / 512;
        uint32_t sec_off = cluster_off % 512;
        uint32_t rem = count - done;

        /* Fast path: aligned multi-sector read coalesced across contiguous clusters up to 128KB */
        if (sec_off == 0 && rem >= 512) {
            uint32_t start_lba = cluster_to_lba(curr) + sec_in_clus;
            uint32_t max_full_secs = rem / 512;
            if (max_full_secs > 256U) max_full_secs = 256U;

            uint32_t avail_secs = spc - sec_in_clus;
            uint32_t run_secs = (avail_secs < max_full_secs) ? avail_secs : max_full_secs;
            uint32_t end_clus = curr, end_idx = cluster_idx;

            /* Advance across contiguous clusters while still needing more full sectors */
            while (run_secs < max_full_secs && (sec_in_clus + run_secs) % spc == 0) {
                uint32_t nxt = fat_next(fnode, end_idx, end_clus);
                if (nxt < 2 || nxt >= eoc_min || nxt != end_clus + 1) break;
                end_clus = nxt;
                end_idx++;
                uint32_t add = spc;
                if (run_secs + add > max_full_secs) add = max_full_secs - run_secs;
                run_secs += add;
            }

            if (bcache_read_file(start_lba, run_secs, buf + done, node->size <= bcache_keep_limit()) != 0) break;
            uint32_t bytes_read = run_secs * 512;
            done += bytes_read;

            /* Advance curr and cluster_off by run_secs */
            uint32_t total_sec_pos = sec_in_clus + run_secs;
            uint32_t clus_adv = total_sec_pos / spc;
            uint32_t new_sec_in_clus = total_sec_pos % spc;
            for (uint32_t c = 0; c < clus_adv; c++) {
                curr = fat_next(fnode, cluster_idx, curr);
                cluster_idx++;
                if (curr < 2 || curr >= eoc_min) break;
            }
            if (curr >= 2 && curr < eoc_min) {
                fnode->cached_clus_idx = cluster_idx;
                fnode->cached_clus_num = curr;
            }
            cluster_off = new_sec_in_clus * 512;
            continue;
        }

        uint32_t lba = cluster_to_lba(curr) + sec_in_clus;
        uint8_t sbuf[512];
        if (bcache_read(lba, sbuf) != 0) break;

        uint32_t chunk = 512 - sec_off;
        if (chunk > rem) chunk = rem;
        memcpy(buf + done, sbuf + sec_off, chunk);

        done += chunk;
        cluster_off += chunk;
        if (cluster_off >= bytes_per_cluster) {
            cluster_off = 0;
            curr = fat_next(fnode, cluster_idx, curr);
            cluster_idx++;
            if (curr >= 2 && curr < eoc_min) {
                fnode->cached_clus_idx = cluster_idx;
                fnode->cached_clus_num = curr;
            }
        }
    }
    return (int) done;
}

static inline void fat_contents_changed(const fat_node_t* fnode) {
#if CONFIG_SHARE_FILE_PAGES
    vma_file_changed(fat16_slot_ino(fnode->dir_sector, fnode->dir_offset, fnode->is_root));
#else
    (void)fnode;
#endif
}

static int fat16_write(vnode_t* node, uint32_t offset, const uint8_t* buf, uint32_t count);

#define FAT_ZERO_SIZE (CONFIG_DISK_REQUEST_KB * 1024U)
#define FAT_GROW_STEP (8U << 20)

/* Make the file longer with zeros, so that nobody can read what the disk had there before */
static __attribute__((noinline)) int fat_extend(vnode_t* node, uint32_t length) {
    uint8_t small[512];
    uint8_t* z = small;
    uint32_t size = sizeof(small), pos = node->size;
    /* Requests as large as the disk takes them: 2 GB in pieces of 512 bytes take a minute */
    if (length > pos && length - pos >= FAT_ZERO_SIZE && (z = (uint8_t*) kmalloc(FAT_ZERO_SIZE)) != 0) size = FAT_ZERO_SIZE;
    else z = small;
    memset(z, 0, size);
    int err = 0;
    while (pos < length) {
        uint32_t chunk = size - pos % size;
        if (chunk > length - pos) chunk = length - pos;
        int w = fat16_write(node, pos, z, chunk);
        if (w <= 0) { err = w < 0 ? w : -EIO; break; }
        pos += (uint32_t) w;
        if (node->size < pos) { err = -EIO; break; } /* its directory entry could not be updated */
    }
    if (z != small) kfree(z);
    return err;
}

static int fat16_write(vnode_t* node, uint32_t offset, const uint8_t* buf, uint32_t count) {
    fat_node_t* fnode = (fat_node_t*) node->fs_data;
    if (!fnode) return -EIO;
    if (count == 0) return 0;
    if (offset >= 0xFFFFFFFFU) return -EFBIG;
    if ((uint64_t)offset + (uint64_t)count > 0xFFFFFFFFULL) {
        count = 0xFFFFFFFFU - offset;
    }
    if (offset > node->size) {
        int err = fat_extend(node, offset);
        if (err != 0) return err;
    }

    uint32_t spc = bpb.sectors_per_cluster;
    uint32_t bytes_per_cluster = spc * 512;
    uint32_t eoc_min = fat_eoc_min();
    fat_contents_changed(fnode);

    if (fnode->first_cluster == 0) {
        fnode->first_cluster = fat_alloc_cluster();
        if (fnode->first_cluster == 0) return -ENOSPC;
        fnode->cached_clus_idx = 0;
        fnode->cached_clus_num = fnode->first_cluster;
    }

    uint32_t cluster_idx = offset / bytes_per_cluster;
    uint32_t cluster_off = offset % bytes_per_cluster;

    uint32_t curr = fnode->first_cluster;
    uint32_t walk_i = 0;
    map_note(fnode, 0, curr);
    if (cluster_idx < fnode->mapped) {
        curr = map_find(fnode, cluster_idx);
        walk_i = cluster_idx;
    } else if (fnode->cached_clus_num >= 2 && fnode->cached_clus_num < eoc_min && cluster_idx >= fnode->cached_clus_idx &&
               fnode->cached_clus_idx >= fnode->mapped) {
        curr = fnode->cached_clus_num;
        walk_i = fnode->cached_clus_idx;
    } else if (fnode->mapped) {
        walk_i = fnode->mapped - 1;
        curr = map_find(fnode, walk_i);
    }
    for (; walk_i < cluster_idx; walk_i++) {
        uint32_t next = fat_next(fnode, walk_i, curr);
        if (next < 2 || next >= eoc_min) {
            next = fat_alloc_cluster();
            if (next == 0) return -ENOSPC;
            fat_set_entry(curr, next);
            map_note(fnode, walk_i + 1, next);
        }
        curr = next;
    }
    fnode->cached_clus_idx = cluster_idx;
    fnode->cached_clus_num = curr;

    uint32_t done = 0;
    while (done < count) {
        uint32_t sec_in_clus = cluster_off / 512;
        uint32_t sec_off = cluster_off % 512;
        uint32_t rem = count - done;

        /* Fast path: aligned multi-sector write coalesced across contiguous clusters up to 128KB */
        if (sec_off == 0 && rem >= 512) {
            uint32_t start_lba = cluster_to_lba(curr) + sec_in_clus;
            uint32_t max_full_secs = rem / 512;
            if (max_full_secs > 256U) max_full_secs = 256U;

            uint32_t avail_secs = spc - sec_in_clus;
            uint32_t run_secs = (avail_secs < max_full_secs) ? avail_secs : max_full_secs;
            uint32_t end_clus = curr, end_idx = cluster_idx;

            while (run_secs < max_full_secs && (sec_in_clus + run_secs) % spc == 0) {
                uint32_t nxt = fat_next(fnode, end_idx, end_clus);
                if (nxt < 2 || nxt >= eoc_min) {
                    nxt = fat_alloc_cluster();
                    if (nxt == 0) break;
                    fat_set_entry(end_clus, nxt);
                    map_note(fnode, end_idx + 1, nxt);
                }
                if (nxt != end_clus + 1) break;
                end_clus = nxt;
                end_idx++;
                uint32_t add = spc;
                if (run_secs + add > max_full_secs) add = max_full_secs - run_secs;
                run_secs += add;
            }

            if (bcache_write_sectors(start_lba, run_secs, buf + done) != 0) break;
            uint32_t written = run_secs * 512;
            done += written;

            uint32_t total_sec_pos = sec_in_clus + run_secs;
            uint32_t clus_adv = total_sec_pos / spc;
            uint32_t new_sec_in_clus = total_sec_pos % spc;
            for (uint32_t c = 0; c < clus_adv; c++) {
                uint32_t next = fat_next(fnode, cluster_idx, curr);
                if (next < 2 || next >= eoc_min) {
                    if (done < count) {
                        next = fat_alloc_cluster();
                        if (next == 0) { curr = eoc_min; break; }
                        fat_set_entry(curr, next);
                        map_note(fnode, cluster_idx + 1, next);
                    }
                }
                curr = next;
                cluster_idx++;
            }
            if (curr >= 2 && curr < eoc_min) {
                fnode->cached_clus_idx = cluster_idx;
                fnode->cached_clus_num = curr;
            }
            cluster_off = new_sec_in_clus * 512;
            if (curr < 2 || curr >= eoc_min) break;
            continue;
        }

        uint32_t lba = cluster_to_lba(curr) + sec_in_clus;
        uint32_t chunk = 512 - sec_off;
        if (chunk > rem) chunk = rem;

        uint8_t sbuf[512];
        if ((uint64_t)offset + done - sec_off >= node->size) {
            memset(sbuf, 0, sizeof(sbuf)); /* nothing of the file in it yet: what the disk has is old */
        } else {
            bcache_read(lba, sbuf);
        }
        memcpy(sbuf + sec_off, buf + done, chunk);
        if (bcache_write(lba, sbuf) != 0) break;

        done += chunk;
        cluster_off += chunk;

        if (cluster_off >= bytes_per_cluster) {
            cluster_off = 0;
            uint32_t next = fat_next(fnode, cluster_idx, curr);
            if (next < 2 || next >= eoc_min) {
                if (done < count) {
                    next = fat_alloc_cluster();
                    if (next == 0) break;
                    fat_set_entry(curr, next);
                    map_note(fnode, cluster_idx + 1, next);
                }
            }
            curr = next;
            cluster_idx++;
            if (curr >= 2 && curr < eoc_min) {
                fnode->cached_clus_idx = cluster_idx;
                fnode->cached_clus_num = curr;
            }
        }
    }

    uint64_t end_pos = (uint64_t)offset + (uint64_t)done;
    if (done > 0 && fnode->dir_sector) {
        fat_dirent_t e;
        uint8_t sbuf[512];
        if (bcache_read(fnode->dir_sector, sbuf) == 0) {
            e = *(fat_dirent_t*)&sbuf[fnode->dir_offset];
            if (end_pos > (uint64_t)node->size) {
                node->size = (uint32_t)end_pos;
                fnode->file_size = node->size;
                e.file_size = node->size;
            }
            dirent_set_cluster(&e, fnode->first_cluster);
            uint16_t cur_date, cur_time;
            epoch_to_fat_datetime(rtc_get_epoch(), &cur_date, &cur_time);
            e.wrt_date = cur_date;
            e.wrt_time = cur_time;
            *(fat_dirent_t*)&sbuf[fnode->dir_offset] = e;
            bcache_write(fnode->dir_sector, sbuf);
        }
    } else if (end_pos > (uint64_t)node->size) {
        node->size = (uint32_t)end_pos;
        fnode->file_size = node->size;

        if (fnode->dir_sector) {
            fat_dirent_t e;
            uint8_t sbuf[512];
            if (bcache_read(fnode->dir_sector, sbuf) == 0) {
                e = *(fat_dirent_t*)&sbuf[fnode->dir_offset];
                e.file_size = node->size;
                dirent_set_cluster(&e, fnode->first_cluster);
                *(fat_dirent_t*)&sbuf[fnode->dir_offset] = e;
                bcache_write(fnode->dir_sector, sbuf);
            }
        }
    }

    return (int) done;
}

static int fat16_create(vnode_t* dir, const char* name, vnode_t** out) {
    fat_node_t* dnode = (fat_node_t*) dir->fs_data;
    if (!dnode || !dnode->is_dir) return -ENOTDIR;

    int v = fat16_validate_name(name);
    if (v != 0) return v;

    if (find_entry_in_dir_lfn(dnode, name, 0, 0, 0, 0, 0)) {
        return -EEXIST;
    }

    char short_83[11];
    int err = fat16_generate_short_alias(dnode, name, short_83);
    if (err != 0) return err;

    fat_dirent_t e;
    for (int i = 0; i < 11; i++) e.name[i] = short_83[i];
    e.attr = FAT_ATTR_ARCHIVE;
    e.nt_res = 0;
    uint16_t cur_date, cur_time;
    epoch_to_fat_datetime(rtc_get_epoch(), &cur_date, &cur_time);
    e.crt_time_tenth = 0;
    e.crt_time = cur_time;
    e.crt_date = cur_date;
    e.lst_acc_date = cur_date;
    e.fst_clus_hi = 0;
    e.wrt_time = cur_time;
    e.wrt_date = cur_date;
    e.fst_clus_lo = 0;
    e.file_size = 0;

    uint32_t sec, off;
    err = write_lfn_set(dnode, name, short_83, &e, &sec, &off);
    if (err != 0) return err;

    fat_node_t* fnode = alloc_fat_node();
    if (!fnode) return -ENOMEM;
    fnode->first_cluster = 0;
    fnode->file_size = 0;
    fnode->is_dir = 0;
    fnode->is_root = 0;
    fnode->dir_sector = sec;
    fnode->dir_offset = off;

    vnode_t* vn = vnode_alloc(VNODE_FILE, &fat16_ops, fnode);
    if (!vn) {
        kfree(fnode);
        return -ENOMEM;
    }
    vn->size = 0;
    *out = vn;
    return 0;
}

static int fat16_mkdir(vnode_t* dir, const char* name, vnode_t** out) {
    fat_node_t* dnode = (fat_node_t*) dir->fs_data;
    if (!dnode || !dnode->is_dir) return -ENOTDIR;

    int v = fat16_validate_name(name);
    if (v != 0) return v;

    if (find_entry_in_dir_lfn(dnode, name, 0, 0, 0, 0, 0)) {
        return -EEXIST;
    }

    char short_83[11];
    int err = fat16_generate_short_alias(dnode, name, short_83);
    if (err != 0) return err;

    uint32_t new_clus = fat_alloc_cluster();
    if (new_clus == 0) return -ENOSPC;

    /* Initialize "." and ".." in new directory cluster */
    uint32_t clus_lba = cluster_to_lba(new_clus);
    uint8_t sbuf[512];
    for (int i = 0; i < 512; i++) sbuf[i] = 0;

    fat_dirent_t* dot = (fat_dirent_t*)&sbuf[0];
    to_dos_name(".", dot->name);
    dot->attr = FAT_ATTR_DIRECTORY;
    dirent_set_cluster(dot, new_clus);

    fat_dirent_t* dotdot = (fat_dirent_t*)&sbuf[32];
    to_dos_name("..", dotdot->name);
    dotdot->attr = FAT_ATTR_DIRECTORY;
    dirent_set_cluster(dotdot, dnode->is_root ? 0 : dnode->first_cluster);

    bcache_write(clus_lba, sbuf);
    for (int i = 0; i < 512; i++) sbuf[i] = 0;
    for (uint32_t s = 1; s < bpb.sectors_per_cluster; s++) {
        bcache_write(clus_lba + s, sbuf);
    }

    fat_dirent_t e;
    for (int i = 0; i < 11; i++) e.name[i] = short_83[i];
    e.attr = FAT_ATTR_DIRECTORY;
    e.nt_res = 0;
    uint16_t cur_date, cur_time;
    epoch_to_fat_datetime(rtc_get_epoch(), &cur_date, &cur_time);
    e.crt_time_tenth = 0;
    e.crt_time = cur_time;
    e.crt_date = cur_date;
    e.lst_acc_date = cur_date;
    e.wrt_time = cur_time;
    e.wrt_date = cur_date;
    dirent_set_cluster(&e, new_clus);
    e.file_size = 0;

    uint32_t sec, off;
    err = write_lfn_set(dnode, name, short_83, &e, &sec, &off);
    if (err != 0) {
        fat_free_chain(new_clus);
        return err;
    }

    fat_node_t* fnode = alloc_fat_node();
    if (!fnode) return -ENOMEM;
    fnode->first_cluster = new_clus;
    fnode->file_size = 0;
    fnode->is_dir = 1;
    fnode->is_root = 0;
    fnode->dir_sector = sec;
    fnode->dir_offset = off;

    vnode_t* vn = vnode_alloc(VNODE_DIR, &fat16_ops, fnode);
    if (!vn) {
        kfree(fnode);
        return -ENOMEM;
    }
    vn->size = 0;
    *out = vn;
    return 0;
}

struct fat_unlink_match {
    uint32_t sec;
    uint32_t off;
    int found_open;
};

static uint32_t s_unlink_number;

static void fat_unlink_cb(vnode_t* vn, void* arg) {
    struct fat_unlink_match* m = (struct fat_unlink_match*) arg;
    if (vn->ops == &fat16_ops) {
        fat_node_t* fn = (fat_node_t*) vn->fs_data;
        if (fn && fn->dir_sector == m->sec && fn->dir_offset == m->off) {
            if (!m->found_open && ++s_unlink_number == 0) s_unlink_number = 1;
            fn->unlinked = s_unlink_number;
            fn->dir_sector = 0; /* the slot can be reused, so later writes must not update it */
            m->found_open = 1;
        }
    }
}

struct fat_rename_match {
    uint32_t old_sec;
    uint32_t old_off;
    uint32_t new_sec;
    uint32_t new_off;
};

static void fat_rename_cb(vnode_t* vn, void* arg) {
    struct fat_rename_match* m = (struct fat_rename_match*) arg;
    if (vn->ops == &fat16_ops) {
        fat_node_t* fn = (fat_node_t*) vn->fs_data;
        if (fn && fn->dir_sector == m->old_sec && fn->dir_offset == m->old_off) {
            fn->dir_sector = m->new_sec;
            fn->dir_offset = m->new_off;
        }
    }
}

static int fat16_unlink(vnode_t* dir, const char* name) {
    fat_node_t* dnode = (fat_node_t*) dir->fs_data;

    fat_dirent_t e;
    uint32_t sec, off, short_idx, lfn_slots;
    if (!find_entry_in_dir_lfn(dnode, name, &e, &sec, &off, &short_idx, &lfn_slots)) {
        return -ENOENT;
    }
    if (e.attr & FAT_ATTR_DIRECTORY) return -EISDIR;

    struct fat_unlink_match m = { sec, off, 0 };
    vfs_for_each_vnode(fat_unlink_cb, &m);

    if (!m.found_open) {
        uint32_t clus = dirent_get_cluster(&e);
        if (clus) fat_free_chain(clus);
    }

    delete_entry_and_lfn(dnode, short_idx, (int)lfn_slots);
    return 0;
}

static int fat16_rmdir(vnode_t* dir, const char* name) {
    fat_node_t* dnode = (fat_node_t*) dir->fs_data;

    fat_dirent_t e;
    uint32_t sec, off, short_idx, lfn_slots;
    if (!find_entry_in_dir_lfn(dnode, name, &e, &sec, &off, &short_idx, &lfn_slots)) {
        return -ENOENT;
    }
    if (!(e.attr & FAT_ATTR_DIRECTORY)) return -ENOTDIR;

    /* Check that directory is empty (only "." and "..") */
    fat_node_t sub;
    memset(&sub, 0, sizeof(sub));
    sub.first_cluster = dirent_get_cluster(&e);
    sub.is_dir = 1;
    sub.is_root = 0;

    uint32_t idx = 0;
    fat_dirent_t sub_e;
    while (read_dir_entry(&sub, idx++, &sub_e, 0, 0)) {
        if ((uint8_t)sub_e.name[0] == 0x00) break;
        if ((uint8_t)sub_e.name[0] == 0xE5) continue;
        if ((sub_e.attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) continue;
        if (sub_e.name[0] == '.' && (sub_e.name[1] == ' ' || (sub_e.name[1] == '.' && sub_e.name[2] == ' '))) {
            continue;
        }
        return -ENOTEMPTY;
    }

    uint32_t clus = dirent_get_cluster(&e);
    if (clus) fat_free_chain(clus);

    delete_entry_and_lfn(dnode, short_idx, (int)lfn_slots);
    return 0;
}

static int fat16_rename(vnode_t* old_dir, const char* old_name, vnode_t* new_dir, const char* new_name) {
    fat_node_t* odnode = (fat_node_t*) old_dir->fs_data;
    fat_node_t* ndnode = (fat_node_t*) new_dir->fs_data;

    int v = fat16_validate_name(old_name);
    if (v != 0) return (v == -EINVAL) ? -ENOENT : v;
    v = fat16_validate_name(new_name);
    if (v != 0) return v;

    fat_dirent_t old_e;
    uint32_t old_sec, old_off, old_idx, old_lfn_slots;
    if (!find_entry_in_dir_lfn(odnode, old_name, &old_e, &old_sec, &old_off, &old_idx, &old_lfn_slots)) {
        return -ENOENT;
    }

    /* A directory must not move into itself: follow the ".." entries from the new place up */
    if (old_e.attr & FAT_ATTR_DIRECTORY) {
        uint32_t up = ndnode->is_root ? 0 : ndnode->first_cluster;
        for (int depth = 0; up >= 2 && up < fat_eoc_min(); depth++) {
            uint8_t sbuf[512];
            if (up == dirent_get_cluster(&old_e)) return -EINVAL;
            if (depth > 1000 || bcache_read(cluster_to_lba(up), sbuf) != 0) return -EIO;
            up = dirent_get_cluster((fat_dirent_t*)&sbuf[32]);
        }
    }

    /* A change of case finds the file itself. Compare the slots: two vnodes can stand for one directory. */
    fat_dirent_t exist_e;
    uint32_t exist_sec = 0, exist_off = 0, exist_idx, exist_lfn_slots;
    int exists = find_entry_in_dir_lfn(ndnode, new_name, &exist_e, &exist_sec, &exist_off, &exist_idx, &exist_lfn_slots);
    int is_same_file = exists && exist_sec == old_sec && exist_off == old_off;

    if (!is_same_file) {
        if (exists) {
            if (old_e.attr & FAT_ATTR_DIRECTORY) {
                if (!(exist_e.attr & FAT_ATTR_DIRECTORY)) return -ENOTDIR;
                /* Check if existing directory is empty (only . and ..) */
                fat_node_t exist_node;
                memset(&exist_node, 0, sizeof(exist_node));
                exist_node.first_cluster = dirent_get_cluster(&exist_e);
                exist_node.is_dir = 1;
                exist_node.is_root = 0;
                uint32_t s_idx = 0;
                fat_dirent_t sub_e;
                uint32_t s_sec, s_off;
                int entry_count = 0;
                while (read_dir_entry(&exist_node, s_idx++, &sub_e, &s_sec, &s_off)) {
                    if ((uint8_t)sub_e.name[0] == 0x00) break;
                    if ((uint8_t)sub_e.name[0] == 0xE5) continue;
                    if ((sub_e.attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) continue;
                    if (dos_name_eq(sub_e.name, ".          ") || dos_name_eq(sub_e.name, "..         ")) continue;
                    entry_count++;
                    break;
                }
                if (entry_count > 0) return -ENOTEMPTY;
                struct fat_unlink_match m = { exist_sec, exist_off, 0 };
                vfs_for_each_vnode(fat_unlink_cb, &m);
                uint32_t ec = dirent_get_cluster(&exist_e);
                if (!m.found_open && ec) fat_free_chain(ec);
                delete_entry_and_lfn(ndnode, exist_idx, (int)exist_lfn_slots);
            } else {
                if (exist_e.attr & FAT_ATTR_DIRECTORY) return -EISDIR;
                struct fat_unlink_match m = { exist_sec, exist_off, 0 };
                vfs_for_each_vnode(fat_unlink_cb, &m);
                uint32_t ec = dirent_get_cluster(&exist_e);
                if (!m.found_open && ec) fat_free_chain(ec);
                delete_entry_and_lfn(ndnode, exist_idx, (int)exist_lfn_slots);
            }
        }
    } else {
        delete_entry_and_lfn(odnode, old_idx, (int)old_lfn_slots);
    }

    char new_83[11];
    int err = fat16_generate_short_alias(ndnode, new_name, new_83);
    if (err != 0) return err;

    fat_dirent_t new_e = old_e;
    for (int i = 0; i < 11; i++) new_e.name[i] = new_83[i];
    uint16_t cur_date, cur_time;
    epoch_to_fat_datetime(rtc_get_epoch(), &cur_date, &cur_time);
    new_e.wrt_date = cur_date;
    new_e.wrt_time = cur_time;

    uint32_t new_sec = old_sec, new_off = old_off;
#ifndef MYOS_CANARY_FAT16_RENAME_NOFLUSH
    err = write_lfn_set(ndnode, new_name, new_83, &new_e, &new_sec, &new_off);
    if (err != 0) return err;

    if (!is_same_file) {
        delete_entry_and_lfn(odnode, old_idx, (int)old_lfn_slots);
    }
#else
    (void)new_e;
#endif

    /* If directory was moved across directories, update its ".." pointer */
    if ((old_e.attr & FAT_ATTR_DIRECTORY) && odnode != ndnode) {
        uint32_t sub_clus = dirent_get_cluster(&old_e);
        if (sub_clus >= 2 && sub_clus < fat_eoc_min()) {
            uint32_t clba = cluster_to_lba(sub_clus);
            uint8_t sbuf[512];
            if (bcache_read(clba, sbuf) == 0) {
                fat_dirent_t* dotdot = (fat_dirent_t*)&sbuf[32];
                dirent_set_cluster(dotdot, ndnode->is_root ? 0 : ndnode->first_cluster);
                bcache_write(clba, sbuf);
            }
        }
    }

    /* Update any open vnode matching old location to new location */
    struct fat_rename_match rm = { old_sec, old_off, new_sec, new_off };
    vfs_for_each_vnode(fat_rename_cb, &rm);

    return 0;
}

/*
 * index is the raw slot number, not a count of files, and the return value says how far to
 * advance (as in tmpfs). So removing files while reading a directory (rm -r) skips nothing.
 */
/* The same rule as vfs_is_symlink: a link is a small file that starts with MYOSLNK */
static int dirent_is_link(const fat_dirent_t* e) {
    uint32_t cluster = dirent_get_cluster(e);
    if ((e->attr & FAT_ATTR_DIRECTORY) || e->file_size < 9 || e->file_size > 1040) return 0;
    if (cluster < 2 || cluster >= total_data_clusters + 2) return 0;
    uint8_t buf[512];
    if (bcache_read(cluster_to_lba(cluster), buf) != 0) return 0;
    return memcmp(buf, "MYOSLNK\n", 8) == 0 && buf[8] != '\0' && buf[8] != '\n' && buf[8] != '\r';
}

static int fat16_readdir(vnode_t* dir, uint32_t index, struct dirent* entry) {
    fat_node_t* dnode = (fat_node_t*) dir->fs_data;
    uint32_t idx = index;
    fat_dirent_t e;
    uint32_t sec, off;
    fat_lfn_accum_t* acc = (fat_lfn_accum_t*) kmalloc(sizeof(fat_lfn_accum_t));
    if (!acc) return 0;
    lfn_accum_reset(acc);

    while (read_dir_entry(dnode, idx++, &e, &sec, &off)) {
        if ((uint8_t)e.name[0] == 0x00) break;
        if ((uint8_t)e.name[0] == 0xE5) { lfn_accum_reset(acc); continue; }
        if ((e.attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) {
            lfn_accum_feed(acc, &e, sec, off);
            continue;
        }
        if (e.attr & FAT_ATTR_VOLUME_ID) { lfn_accum_reset(acc); continue; }

        char name_buf[NAME_MAX + 1];
        if (!lfn_accum_get_name(acc, &e, name_buf, sizeof(name_buf))) {
            from_dos_name(e.name, name_buf);
        }
        int l = 0;
        while (name_buf[l] && l < (int)sizeof(entry->d_name) - 1) {
            entry->d_name[l] = name_buf[l];
            l++;
        }
        entry->d_name[l] = '\0';
        entry->d_type = (e.attr & FAT_ATTR_DIRECTORY) ? 2 : 1;
        entry->d_size = e.file_size;
        entry->d_link = dirent_is_link(&e) ? 1 : 2;
        entry->d_ino = fat16_slot_ino(sec, off, 0);
        kfree(acc);
        return (int)(idx - index);
    }
    kfree(acc);
    return 0;
}

static int fat16_truncate(vnode_t* node, uint32_t length) {
    if (!node || node->type == VNODE_DIR) return -EISDIR;
    fat_node_t* fnode = (fat_node_t*) node->fs_data;
    if (!fnode || fnode->is_dir) return -EISDIR;
    if (length == node->size) return 0;
    fat_contents_changed(fnode);
    if (length == 0) {
        if (fnode->first_cluster) {
            fat_free_chain(fnode->first_cluster);
            fnode->first_cluster = 0;
        }
        fat_node_invalidate_cursor(fnode);
        node->size = 0;
        fnode->file_size = 0;

        if (fnode->dir_sector) {
            fat_dirent_t e;
            uint8_t sbuf[512];
            if (bcache_read(fnode->dir_sector, sbuf) == 0) {
                e = *(fat_dirent_t*)&sbuf[fnode->dir_offset];
                e.file_size = 0;
                dirent_set_cluster(&e, 0);
                *(fat_dirent_t*)&sbuf[fnode->dir_offset] = e;
                bcache_write(fnode->dir_sector, sbuf);
            }
        }
        return 0;
    }
    if (length > node->size) return fat_extend(node, length);
    /* Shrink to 0 < length < node->size */
    uint32_t bpc = bpb.sectors_per_cluster * 512U;
    uint32_t keep = (uint32_t)(((uint64_t)length + (uint64_t)bpc - 1ULL) / (uint64_t)bpc);
    uint32_t eoc_min = fat_eoc_min();
    if (fnode->first_cluster && keep > 0) {
        uint32_t cur = fat_walk_cluster(fnode, keep - 1);
        if (cur >= 2 && cur < eoc_min) {
            uint32_t rest = fat_get_entry(cur);
            if (rest >= 2 && rest < eoc_min) {
                fat_set_entry(cur, fat_eoc_val());
                fat_free_chain(rest);
            }
        }
    }
    fat_node_invalidate_cursor(fnode);
    node->size = length;
    fnode->file_size = length;
    if (fnode->dir_sector) {
        uint8_t sbuf[512];
        if (bcache_read(fnode->dir_sector, sbuf) == 0) {
            fat_dirent_t* e = (fat_dirent_t*)&sbuf[fnode->dir_offset];
            e->file_size = length;
            bcache_write(fnode->dir_sector, sbuf);
        }
    }
    return 0;
}

static int fat16_stat(vnode_t* node, struct stat* st) {
    fat_node_t* fnode = (fat_node_t*) node->fs_data;
    st->st_dev = 0;
    st->st_ino = fat16_slot_ino(fnode->dir_sector, fnode->dir_offset, fnode->is_root);
    st->st_mode = (node->type == VNODE_DIR) ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    st->st_nlink = 1;
    st->st_size = node->size;
    st->st_blksize = 512;
    st->st_blocks = (uint32_t)(((uint64_t)node->size + 511ULL) / 512ULL);

    uint32_t mtime = 0;
    uint32_t ctime = 0;
    if (fnode->dir_sector) {
        uint8_t sbuf[512];
        if (bcache_read(fnode->dir_sector, sbuf) == 0) {
            fat_dirent_t* e = (fat_dirent_t*)&sbuf[fnode->dir_offset];
            mtime = fat_datetime_to_epoch(e->wrt_date, e->wrt_time);
            ctime = fat_datetime_to_epoch(e->crt_date, e->crt_time);
        }
    }
    st->st_mtime = mtime ? mtime : rtc_get_boot_epoch();
    st->st_ctime = ctime ? ctime : st->st_mtime;
    st->st_atime = st->st_mtime;
    return 0;
}

static short fat16_poll(vnode_t* node, short events, void** chan_out) {
    (void) node;
    (void) chan_out;
    return (POLLIN | POLLOUT) & events;
}

static int fat16_locked_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    kmutex_lock(&fat_mutex);
    int r = fat16_lookup(dir, name, out);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_read(vnode_t* node, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    kmutex_lock(&fat_mutex);
    kmutex_begin_long_op(&fat_mutex);
    int r = fat16_read(node, offset, buf, count);
    kmutex_end_long_op(&fat_mutex);
    kmutex_unlock(&fat_mutex);
    return r;
}

/* Each open has its own vnode. Tell those of the same file about a new size or first cluster. */
static void fat_share_cb(vnode_t* vn, void* arg) {
    const vnode_t* from = (const vnode_t*) arg;
    const fat_node_t* src = (const fat_node_t*) from->fs_data;
    if (vn == from || vn->ops != &fat16_ops) return;
    fat_node_t* fn = (fat_node_t*) vn->fs_data;
    if (!fn || fn->is_dir || fn->unlinked != src->unlinked) return;
    if (!fn->unlinked && (fn->dir_sector != src->dir_sector || fn->dir_offset != src->dir_offset)) return;
    vn->size = from->size;
    fn->file_size = src->file_size;
    fn->first_cluster = src->first_cluster;
    fat_node_invalidate_cursor(fn); /* the clusters it points to can be gone */
}

static void fat_share_state(vnode_t* node, uint32_t old_size, uint32_t old_cluster) {
    const fat_node_t* fn = (const fat_node_t*) node->fs_data;
    if (fn && (fn->dir_sector || fn->unlinked) && (node->size != old_size || fn->first_cluster != old_cluster))
        vfs_for_each_vnode(fat_share_cb, node);
}

/* The zeros for a much longer file, a part at a time: others can use the disk in between, and a
 * program that was killed stops. The rest is done by the caller. */
static int fat_grow_in_steps(vnode_t* node, uint32_t length) {
    int r = 0;
    if (node->type == VNODE_DIR || !node->fs_data) return 0;
    for (uint32_t pos = node->size; r == 0 && pos < length && length - pos > FAT_GROW_STEP; ) {
        pos += FAT_GROW_STEP;
        process_t* me = scheduler_current();
        if (me && (me->sig_pending & sigmask(SIGKILL))) return -EINTR;
        kmutex_lock(&fat_mutex);
        kmutex_begin_long_op(&fat_mutex);
        uint32_t old_size = node->size, old_cluster = ((fat_node_t*) node->fs_data)->first_cluster;
        if (pos > node->size) r = fat_extend(node, pos);
        fat_share_state(node, old_size, old_cluster);
        kmutex_end_long_op(&fat_mutex);
        kmutex_unlock(&fat_mutex);
    }
    return r;
}

static int fat16_locked_write(vnode_t* node, uint64_t offset64, const uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, -EFBIG);
    int grown = count ? fat_grow_in_steps(node, offset) : 0;
    if (grown != 0) return grown;
    kmutex_lock(&fat_mutex);
    kmutex_begin_long_op(&fat_mutex);
    uint32_t old_size = node->size, old_cluster = ((fat_node_t*) node->fs_data)->first_cluster;
    int r = fat16_write(node, offset, buf, count);
    fat_share_state(node, old_size, old_cluster);
    kmutex_end_long_op(&fat_mutex);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_create(vnode_t* dir, const char* name, vnode_t** out) {
    kmutex_lock(&fat_mutex);
    int r = fat16_create(dir, name, out);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_mkdir(vnode_t* dir, const char* name, vnode_t** out) {
    kmutex_lock(&fat_mutex);
    int r = fat16_mkdir(dir, name, out);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_unlink(vnode_t* dir, const char* name) {
    kmutex_lock(&fat_mutex);
    int r = fat16_unlink(dir, name);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_rmdir(vnode_t* dir, const char* name) {
    kmutex_lock(&fat_mutex);
    int r = fat16_rmdir(dir, name);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_rename(vnode_t* old_dir, const char* old_name, vnode_t* new_dir, const char* new_name) {
    kmutex_lock(&fat_mutex);
    int r = fat16_rename(old_dir, old_name, new_dir, new_name);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    kmutex_lock(&fat_mutex);
    int r = fat16_readdir(dir, index, entry);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_truncate(vnode_t* node, uint64_t length64) {
    FS_POS32(length, length64, -EFBIG);
    int grown = fat_grow_in_steps(node, length);
    if (grown != 0) return grown;
    kmutex_lock(&fat_mutex);
    kmutex_begin_long_op(&fat_mutex);
    uint32_t old_size = node->size, old_cluster = ((fat_node_t*) node->fs_data)->first_cluster;
    int r = fat16_truncate(node, length);
    fat_share_state(node, old_size, old_cluster);
    kmutex_end_long_op(&fat_mutex);
    kmutex_unlock(&fat_mutex);
    return r;
}

static int fat16_locked_stat(vnode_t* node, struct stat* st) {
    kmutex_lock(&fat_mutex);
    int r = fat16_stat(node, st);
    kmutex_unlock(&fat_mutex);
    return r;
}

static const struct fs_ops fat16_ops = {
    .lookup   = fat16_locked_lookup,
    .read     = fat16_locked_read,
    .write    = fat16_locked_write,
    .create   = fat16_locked_create,
    .mkdir    = fat16_locked_mkdir,
    .unlink   = fat16_locked_unlink,
    .rmdir    = fat16_locked_rmdir,
    .rename   = fat16_locked_rename,
    .readdir  = fat16_locked_readdir,
    .truncate = fat16_locked_truncate,
    .stat     = fat16_locked_stat,
    .poll     = fat16_poll,
    .cleanup  = fat16_cleanup
};

static vnode_t fat16_root_vnode;

int fat16_init(void) {
    kmutex_init(&fat_mutex, "fat16");
    uint8_t boot_sector[512];
    if (bcache_read(0, boot_sector) != 0) {
        return -1;
    }

    bpb = *(fat_bpb_t*) boot_sector;
    if (bpb.bytes_per_sector != 512 || bpb.sectors_per_cluster == 0 || bpb.reserved_sectors == 0 || bpb.fats == 0) {
        return -1;
    }

    bpb32 = *(fat32_ebpb_t*)(boot_sector + 36);
    fat_sectors_per_fat = bpb.sectors_per_fat ? (uint32_t)bpb.sectors_per_fat : bpb32.sectors_per_fat_32;
    if (fat_sectors_per_fat == 0) return -1;

    fat_start_lba = bpb.reserved_sectors;
    root_dir_start_lba = fat_start_lba + ((uint32_t) bpb.fats * fat_sectors_per_fat);
    root_dir_sectors = (((uint32_t) bpb.root_entries * 32) + 511) / 512;
    data_start_lba = root_dir_start_lba + root_dir_sectors;

    uint32_t total_sectors = bpb.total_sectors_16 ? (uint32_t)bpb.total_sectors_16 : bpb.total_sectors_32;
    if (total_sectors <= data_start_lba) return -1;
    total_data_clusters = (total_sectors - data_start_lba) / bpb.sectors_per_cluster;

    is_fat32 = (bpb.sectors_per_fat == 0 && bpb.root_entries == 0 && total_data_clusters >= 65525U) ? 1 : 0;
    fat32_root_cluster = is_fat32 ? (bpb32.root_cluster >= 2 ? bpb32.root_cluster : 2) : 0;
    fat32_fsinfo_sector = 0;
    fsinfo_free_count = 0xFFFFFFFFU;
    fsinfo_dirty = 0;
    last_alloc_cluster = 2;

    if (is_fat32 && bpb32.fs_info_sector > 0 && bpb32.fs_info_sector < bpb.reserved_sectors) {
        uint8_t fsibuf[512];
        if (bcache_read(bpb32.fs_info_sector, fsibuf) == 0 &&
            *(uint32_t*)&fsibuf[0] == 0x41615252U &&
            *(uint32_t*)&fsibuf[484] == 0x61417272U &&
            *(uint32_t*)&fsibuf[508] == 0xAA550000U) {
            fat32_fsinfo_sector = bpb32.fs_info_sector;
            fsinfo_free_count = *(uint32_t*)&fsibuf[488];
            uint32_t next_hint = *(uint32_t*)&fsibuf[492];
            if (next_hint >= 2 && next_hint < total_data_clusters + 2) {
                last_alloc_cluster = next_hint;
            }
        }
    }

    fat16_root_node.first_cluster = is_fat32 ? fat32_root_cluster : 0;
    fat16_root_node.file_size = 0;
    fat16_root_node.is_dir = 1;
    fat16_root_node.is_root = 1;
    fat16_root_node.unlinked = 0;
    fat16_root_node.dir_sector = 0;
    fat16_root_node.dir_offset = 0;
    fat16_root_node.cached_clus_idx = 0;
    fat16_root_node.cached_clus_num = fat16_root_node.first_cluster;

    fat16_root_vnode.type = VNODE_DIR;
    fat16_root_vnode.size = 0;
    fat16_root_vnode.fs_data = &fat16_root_node;
    fat16_root_vnode.ops = &fat16_ops;
    fat16_root_vnode.refcount = 1000;
    fat16_root_vnode.parent = 0;

    serial_printf("[fat] Mounted %s (clusters=%u, spc=%u, cluster_bytes=%u, root_clus=%u, fsinfo=%u)\n",
                  is_fat32 ? "FAT32" : "FAT16", total_data_clusters, bpb.sectors_per_cluster,
                  bpb.sectors_per_cluster * 512U, fat32_root_cluster, fat32_fsinfo_sector);
    return 0;
}

int fat16_is_fat32(void) {
    return is_fat32;
}

uint32_t fat16_total_sectors(void) {
    return bpb.total_sectors_16 ? bpb.total_sectors_16 : bpb.total_sectors_32;
}

vnode_t* fat16_get_root(void) {
    return &fat16_root_vnode;
}
