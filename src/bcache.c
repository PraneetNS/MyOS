#include "bcache.h"
#include "blkdev.h"
#include "pmm.h"
#include "paging.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include <string.h>

#define BCACHE_HASH_BUCKETS  CONFIG_BCACHE_BUCKETS
#define BCACHE_HASH_MASK     (BCACHE_HASH_BUCKETS - 1U)
#define BCACHE_MAX_BLOCKS    ((BCACHE_MAX_KB * 1024U) / BCACHE_BLOCK_SIZE)
#define BCACHE_MAX_PAGES     (BCACHE_MAX_BLOCKS / 8U)
#define BCACHE_EVICT_SECTORS (BLKDEV_MAX_SECTORS < 32U ? BLKDEV_MAX_SECTORS : 32U)

typedef struct {
    uint32_t lba;
    int32_t  hash_next;
    int32_t  hash_prev;
    int32_t  lru_prev;
    int32_t  lru_next;
    uint8_t  valid;
    uint8_t  dirty;
} bcache_meta_t;

static bcache_meta_t* s_meta = NULL;
static uint8_t*       s_pages[BCACHE_MAX_PAGES];
static int32_t        s_hash_head[BCACHE_HASH_BUCKETS];
static uint32_t       s_num_blocks = 0;
static uint32_t       s_num_pages = 0;
static uint32_t       s_configured_kb = 0;

static int32_t        s_lru_head = -1; /* Most recently used */
static int32_t        s_lru_tail = -1; /* Least recently used */
static int32_t        s_free_next = 0; /* Bump index for never-used slots */

static uint8_t*       s_io_buf = NULL;    /* 128 KB staging buffer for multi-sector DMA */
static uint8_t*       s_evict_buf = NULL; /* 16 KB buffer for dirty victim eviction (separate from s_io_buf) */
static uint32_t*      s_dirty_slots = NULL;

static kmutex_t       bcache_mutex;
static uint64_t       bcache_hits = 0;
static uint64_t       bcache_misses = 0;
static uint64_t       bcache_ra_sectors = 0;
static uint64_t       bcache_evictions = 0;
static uint64_t       bcache_bypass_sectors = 0;

/* Sequential read-ahead tracking */
static uint32_t       s_last_miss_end = 0;
static uint32_t       s_seq_streak = 0;

static inline uint8_t* slot_data(int32_t slot) {
    return s_pages[(uint32_t)slot >> 3] + (((uint32_t)slot & 7U) * BCACHE_BLOCK_SIZE);
}

void bcache_configure_kb(uint32_t kb) {
    if (kb < BCACHE_MIN_KB) kb = BCACHE_MIN_KB;
    if (kb > BCACHE_MAX_KB) kb = BCACHE_MAX_KB;
    /* Round down to 4KB multiple */
    kb &= ~3U;
    s_configured_kb = kb;
}

uint32_t bcache_size_kb(void) {
    return (s_num_blocks * BCACHE_BLOCK_SIZE) / 1024U;
}

void bcache_get_stats(uint64_t* hits, uint64_t* misses) {
    if (hits) *hits = bcache_hits;
    if (misses) *misses = bcache_misses;
}

void bcache_get_ext_stats(uint64_t* evictions, uint64_t* bypass_sectors) {
    if (evictions) *evictions = bcache_evictions;
    if (bypass_sectors) *bypass_sectors = bcache_bypass_sectors;
}

void bcache_reset_stats(void) {
    bcache_hits = 0;
    bcache_misses = 0;
    bcache_ra_sectors = 0;
    bcache_evictions = 0;
    bcache_bypass_sectors = 0;
}

static void lru_remove(int32_t slot) {
    int32_t p = s_meta[slot].lru_prev;
    int32_t n = s_meta[slot].lru_next;
    if (p >= 0) s_meta[p].lru_next = n;
    else if (s_lru_head == slot) s_lru_head = n;
    if (n >= 0) s_meta[n].lru_prev = p;
    else if (s_lru_tail == slot) s_lru_tail = p;
    s_meta[slot].lru_prev = -1;
    s_meta[slot].lru_next = -1;
}

static void lru_push_head(int32_t slot) {
    s_meta[slot].lru_prev = -1;
    s_meta[slot].lru_next = s_lru_head;
    if (s_lru_head >= 0) s_meta[s_lru_head].lru_prev = slot;
    else s_lru_tail = slot;
    s_lru_head = slot;
}

static void lru_touch(int32_t slot) {
    if (s_lru_head == slot) return;
    lru_remove(slot);
    lru_push_head(slot);
}

static void hash_remove(int32_t slot) {
    uint32_t b = s_meta[slot].lba & BCACHE_HASH_MASK;
    int32_t p = s_meta[slot].hash_prev;
    int32_t n = s_meta[slot].hash_next;
    if (p >= 0) s_meta[p].hash_next = n;
    else if (s_hash_head[b] == slot) s_hash_head[b] = n;
    if (n >= 0) s_meta[n].hash_prev = p;
    s_meta[slot].hash_prev = -1;
    s_meta[slot].hash_next = -1;
}

static void hash_insert(int32_t slot) {
    uint32_t b = s_meta[slot].lba & BCACHE_HASH_MASK;
    int32_t head = s_hash_head[b];
    s_meta[slot].hash_prev = -1;
    s_meta[slot].hash_next = head;
    if (head >= 0) s_meta[head].hash_prev = slot;
    s_hash_head[b] = slot;
}

static int32_t find_slot(uint32_t lba) {
    uint32_t b = lba & BCACHE_HASH_MASK;
    int32_t cur = s_hash_head[b];
    while (cur >= 0) {
        if (s_meta[cur].valid && s_meta[cur].lba == lba) {
            return cur;
        }
        cur = s_meta[cur].hash_next;
    }
    return -1;
}

void bcache_init(void) {
    kmutex_init(&bcache_mutex, "bcache");

    uint32_t target_kb = s_configured_kb ? s_configured_kb : BCACHE_DEFAULT_KB;
    /* Keep -m 64 low-memory boots comfortable: cap at 1MB if total RAM < 96MB */
    if (!s_configured_kb && pmm_total_count() < 24576ULL) {
        target_kb = BCACHE_MIN_KB;
    }
#if CONFIG_BCACHE_RAM_SHARE
    if (!s_configured_kb) target_kb = (uint32_t)(pmm_total_count() * 4U / CONFIG_BCACHE_RAM_SHARE);
#endif
    if (target_kb < BCACHE_MIN_KB) target_kb = BCACHE_MIN_KB;
    if (target_kb > BCACHE_MAX_KB) target_kb = BCACHE_MAX_KB;

    uint32_t target_pages = target_kb / 4U;
    if (target_pages > BCACHE_MAX_PAGES) target_pages = BCACHE_MAX_PAGES;

    s_num_pages = 0;
    for (uint32_t i = 0; i < target_pages; i++) {
        uint64_t phys = pmm_alloc_frame();
        if (!phys) break;
        s_pages[s_num_pages] = (uint8_t*) P2V(phys);
        s_num_pages++;
    }
    s_num_blocks = s_num_pages * 8U;

    s_meta = (bcache_meta_t*) kmalloc(sizeof(bcache_meta_t) * s_num_blocks);
    s_io_buf = (uint8_t*) kmalloc(BLKDEV_MAX_SECTORS * BCACHE_BLOCK_SIZE);
    s_evict_buf = (uint8_t*) kmalloc(BCACHE_EVICT_SECTORS * BCACHE_BLOCK_SIZE);
    s_dirty_slots = (uint32_t*) kmalloc(sizeof(uint32_t) * s_num_blocks);

    for (uint32_t i = 0; i < BCACHE_HASH_BUCKETS; i++) {
        s_hash_head[i] = -1;
    }
    for (uint32_t i = 0; i < s_num_blocks; i++) {
        s_meta[i].lba = 0;
        s_meta[i].hash_next = -1;
        s_meta[i].hash_prev = -1;
        s_meta[i].lru_prev = -1;
        s_meta[i].lru_next = -1;
        s_meta[i].valid = 0;
        s_meta[i].dirty = 0;
    }

    s_lru_head = -1;
    s_lru_tail = -1;
    s_free_next = 0;
    s_last_miss_end = 0;
    s_seq_streak = 0;
    bcache_hits = 0;
    bcache_misses = 0;
    bcache_ra_sectors = 0;

    serial_printf("[bcache] Initialized %u KB (%u x 512B blocks, hash=%u buckets, read-ahead enabled)\n",
                  bcache_size_kb(), s_num_blocks, BCACHE_HASH_BUCKETS);
}

static int32_t pick_victim(void) {
    if ((uint32_t)s_free_next < s_num_blocks) {
        return s_free_next++;
    }

    int32_t victim = s_lru_tail;
    if (victim < 0) return -1;

    if (s_meta[victim].dirty) {
        /* Opportunistically coalesce adjacent dirty blocks starting at victim->lba */
        uint32_t base_lba = s_meta[victim].lba;
        int32_t flush_slots[BCACHE_EVICT_SECTORS];
        uint32_t run = 0;
        while (run < BCACHE_EVICT_SECTORS) {
            int32_t sl = (run == 0) ? victim : find_slot(base_lba + run);
            if (sl < 0 || !s_meta[sl].dirty) break;
            memcpy(s_evict_buf + run * BCACHE_BLOCK_SIZE, slot_data(sl), BCACHE_BLOCK_SIZE);
            flush_slots[run] = sl;
            run++;
        }
        kmutex_begin_long_op(&bcache_mutex);
        if (blkdev_write(base_lba, run, s_evict_buf) != 0) {
            return -1;
        }
        for (uint32_t k = 0; k < run; k++) {
            s_meta[flush_slots[k]].dirty = 0;
        }
    }

    hash_remove(victim);
    lru_remove(victim);
    s_meta[victim].valid = 0;
    s_meta[victim].dirty = 0;
    bcache_evictions++;
    return victim;
}

static int32_t insert_clean_block(uint32_t lba, const uint8_t* data) {
    int32_t existing = find_slot(lba);
    if (existing >= 0) {
        /* Never clobber dirty cached data */
        if (!s_meta[existing].dirty) {
            memcpy(slot_data(existing), data, BCACHE_BLOCK_SIZE);
        }
        lru_touch(existing);
        return existing;
    }
    int32_t slot = pick_victim();
    if (slot < 0) return -1;
    memcpy(slot_data(slot), data, BCACHE_BLOCK_SIZE);
    s_meta[slot].lba = lba;
    s_meta[slot].valid = 1;
    s_meta[slot].dirty = 0;
    hash_insert(slot);
    lru_push_head(slot);
    return slot;
}

int bcache_read_sectors(uint32_t lba, uint32_t count, uint8_t* out) {
    if (!out || count == 0) return 0;
    if (!s_meta || !s_io_buf) return -1;

    kmutex_lock(&bcache_mutex);

    uint64_t disk_cap = blkdev_capacity_sectors();
    uint32_t max_req  = blkdev_max_sectors();
    if (max_req > BLKDEV_MAX_SECTORS) max_req = BLKDEV_MAX_SECTORS;

    uint32_t i = 0;
    while (i < count) {
        uint32_t cur_lba = lba + i;
        int32_t slot = find_slot(cur_lba);
        if (slot >= 0) {
            bcache_hits++;
            lru_touch(slot);
            memcpy(out + i * BCACHE_BLOCK_SIZE, slot_data(slot), BCACHE_BLOCK_SIZE);
            i++;
            continue;
        }

        /* Count contiguous missing sectors within the caller's request */
        uint32_t miss_cnt = 1;
        while (i + miss_cnt < count && miss_cnt < max_req) {
            if (find_slot(cur_lba + miss_cnt) >= 0) break;
            miss_cnt++;
        }

        /* Streaming bypass: large contiguous uncached reads (>= 32 KB) DMA directly into caller's
           buffer without evicting hot FAT/directory/binary metadata from the 2 MB bcache. */
        if (miss_cnt >= 64U) {
            bcache_misses += miss_cnt;
            bcache_bypass_sectors += miss_cnt;
            kmutex_begin_long_op(&bcache_mutex);
            if (blkdev_read(cur_lba, miss_cnt, out + i * BCACHE_BLOCK_SIZE) != 0) {
                kmutex_unlock(&bcache_mutex);
                return -1;
            }
            s_last_miss_end = cur_lba + miss_cnt;
            i += miss_cnt;
            continue;
        }

        /* Sequential read-ahead: prefetch extra sectors in the same DMA request */
        if (cur_lba == s_last_miss_end) {
            if (s_seq_streak < 16U) s_seq_streak++;
        } else {
            s_seq_streak = 0;
        }

        uint32_t fetch_cnt = miss_cnt;
        if (i + miss_cnt == count) {
            uint32_t ra_target = 0;
            if (blkdev_is_dma()) {
                ra_target = (s_seq_streak >= 1U) ? 64U : 32U; /* 16-32 KB read-ahead */
            } else if (s_seq_streak >= 2U) {
                ra_target = 16U; /* Modest 8KB read-ahead on ATA PIO */
            }
            uint32_t max_fetch = miss_cnt + ra_target;
            if (max_fetch > max_req) max_fetch = max_req;
            if (cur_lba < disk_cap && (uint64_t)max_fetch > disk_cap - cur_lba) {
                max_fetch = (uint32_t)(disk_cap - cur_lba);
            }
            while (fetch_cnt < max_fetch) {
                if (find_slot(cur_lba + fetch_cnt) >= 0) break;
                fetch_cnt++;
            }
        }

        bcache_misses += miss_cnt;
        if (fetch_cnt > miss_cnt) {
            bcache_ra_sectors += (fetch_cnt - miss_cnt);
        }

        kmutex_begin_long_op(&bcache_mutex);
        if (blkdev_read(cur_lba, fetch_cnt, s_io_buf) != 0) {
            kmutex_unlock(&bcache_mutex);
            return -1;
        }

        /* Copy requested sectors to caller and populate cache with all fetched sectors */
        memcpy(out + i * BCACHE_BLOCK_SIZE, s_io_buf, miss_cnt * BCACHE_BLOCK_SIZE);
        for (uint32_t k = 0; k < fetch_cnt; k++) {
            insert_clean_block(cur_lba + k, s_io_buf + k * BCACHE_BLOCK_SIZE);
        }

        s_last_miss_end = cur_lba + fetch_cnt;
        i += miss_cnt;
    }

    kmutex_unlock(&bcache_mutex);
    return 0;
}

int bcache_read(uint32_t lba, uint8_t* out) {
    return bcache_read_sectors(lba, 1, out);
}

int bcache_write_sectors(uint32_t lba, uint32_t count, const uint8_t* in) {
    if (!in || count == 0) return 0;
    if (!s_meta || !s_io_buf) return -1;

    kmutex_lock(&bcache_mutex);
    /* Streaming bypass: large contiguous writes (>= 32 KB) DMA directly in up-to-128KB bursts so
       multi-GB writes do not thrash LRU; any already-cached overlapping blocks are refreshed cleanly. */
    if (count >= 64U) {
        uint32_t max_req = blkdev_max_sectors();
        if (max_req > BLKDEV_MAX_SECTORS) max_req = BLKDEV_MAX_SECTORS;
        uint32_t done = 0;
        kmutex_begin_long_op(&bcache_mutex);
        while (done < count) {
            uint32_t chunk = count - done;
            if (chunk > max_req) chunk = max_req;
            if (blkdev_write(lba + done, chunk, in + done * BCACHE_BLOCK_SIZE) != 0) {
                kmutex_unlock(&bcache_mutex);
                return -1;
            }
            done += chunk;
        }
        for (uint32_t i = 0; i < count; i++) {
            int32_t slot = find_slot(lba + i);
            if (slot >= 0) {
                memcpy(slot_data(slot), in + i * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
                s_meta[slot].dirty = 0;
            }
        }
        bcache_bypass_sectors += count;
        kmutex_unlock(&bcache_mutex);
        return 0;
    }

    for (uint32_t i = 0; i < count; i++) {
        uint32_t cur_lba = lba + i;
        int32_t slot = find_slot(cur_lba);
        if (slot < 0) {
            slot = pick_victim();
            if (slot < 0) {
                kmutex_unlock(&bcache_mutex);
                return -1;
            }
            s_meta[slot].lba = cur_lba;
            s_meta[slot].valid = 1;
            hash_insert(slot);
            lru_push_head(slot);
        } else {
            lru_touch(slot);
        }
        memcpy(slot_data(slot), in + i * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
        s_meta[slot].dirty = 1;
    }
    kmutex_unlock(&bcache_mutex);
    return 0;
}

int bcache_write(uint32_t lba, const uint8_t* in) {
    return bcache_write_sectors(lba, 1, in);
}

extern void fat16_sync_fsinfo(void);

int bcache_sync(void) {
    if (!s_meta || !s_io_buf || !s_dirty_slots) return 0;

    fat16_sync_fsinfo();
    kmutex_lock(&bcache_mutex);
    kmutex_begin_long_op(&bcache_mutex);
    uint32_t ndirty = 0;
    for (uint32_t i = 0; i < s_num_blocks; i++) {
        if (s_meta[i].valid && s_meta[i].dirty) {
            s_dirty_slots[ndirty++] = i;
        }
    }

    /* Shell sort dirty slots by ascending LBA so adjacent dirty sectors coalesce into 128KB DMA writes */
    for (uint32_t gap = ndirty / 2; gap > 0; gap /= 2) {
        for (uint32_t i = gap; i < ndirty; i++) {
            uint32_t tmp = s_dirty_slots[i];
            uint32_t tmp_lba = s_meta[tmp].lba;
            uint32_t j = i;
            while (j >= gap && s_meta[s_dirty_slots[j - gap]].lba > tmp_lba) {
                s_dirty_slots[j] = s_dirty_slots[j - gap];
                j -= gap;
            }
            s_dirty_slots[j] = tmp;
        }
    }

    int err = 0;
    uint32_t max_req = blkdev_max_sectors();
    if (max_req > BLKDEV_MAX_SECTORS) max_req = BLKDEV_MAX_SECTORS;

    uint32_t idx = 0;
    while (idx < ndirty) {
        uint32_t start_lba = s_meta[s_dirty_slots[idx]].lba;
        uint32_t run = 1;
        while (idx + run < ndirty && run < max_req) {
            if (s_meta[s_dirty_slots[idx + run]].lba != start_lba + run) break;
            run++;
        }
        for (uint32_t k = 0; k < run; k++) {
            memcpy(s_io_buf + k * BCACHE_BLOCK_SIZE,
                   slot_data((int32_t)s_dirty_slots[idx + k]),
                   BCACHE_BLOCK_SIZE);
        }
        if (blkdev_write(start_lba, run, s_io_buf) != 0) {
            err = -1;
        } else {
            for (uint32_t k = 0; k < run; k++) {
                s_meta[s_dirty_slots[idx + k]].dirty = 0;
            }
        }
        idx += run;
    }

    kmutex_end_long_op(&bcache_mutex);
    kmutex_unlock(&bcache_mutex);

    /* Everything is handed over; now the disk makes it permanent, which can take seconds. Without
     * the lock, because otherwise nobody could read a file meanwhile. */
    if (blkdev_flush() != 0) {
        err = -1;
    }
    return err;
}
