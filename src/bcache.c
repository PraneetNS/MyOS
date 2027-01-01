#include "bcache.h"
#include "blkdev.h"
#include "pmm.h"
#include "paging.h"
#include "kheap.h"
#include "kmutex.h"
#include "scheduler.h"
#include "process.h"
#include "serial.h"
#include "vga.h"
#include "io.h"
#include <string.h>

/*
 * Blocks of 512 bytes, eight in a frame. The first frames are there from the start and stay. More come one by one
 * as they are needed, up to a share of the RAM, and go back when frames get short, see bcache_reclaim().
 *
 * That can happen at any moment, also while somebody holds the lock and waits for the disk or for the memory of a
 * program. So the lists change only with interrupts off, and the block that is being copied is marked in s_pin.
 */
#define BCACHE_HASH_MASK     (s_hash_buckets - 1U)
#define META_PER_FRAME       128U    /* descriptions of the blocks of 16 frames in one frame */
#define DIRTY_MAX            4096U   /* 2 MB at most wait to be written, so that a crash cannot cost more */
#define BCACHE_EVICT_SECTORS (BLKDEV_MAX_SECTORS < 32U ? BLKDEV_MAX_SECTORS : 32U)

typedef struct {
    uint32_t lba;
    int32_t  hash_next;
    int32_t  hash_prev;
    int32_t  lru_prev;
    int32_t  lru_next;
    uint8_t  valid;
    uint8_t  dirty;
    uint8_t  listed;     /* in s_dirty_slots */
} bcache_meta_t;
_Static_assert(sizeof(bcache_meta_t) * META_PER_FRAME <= FRAME_SIZE, "descriptions do not fit");

static bcache_meta_t** s_meta_frames = NULL; /* NULL as long as none of its blocks was used */
static uint32_t*      s_frames = NULL;       /* frame numbers; for a frame that is gone FRAME_GONE + the next such */
static int32_t*       s_hash_head = NULL;
static uint32_t       s_hash_buckets = 0;
static uint32_t       s_base_pages = 0;      /* those that stay */
static uint32_t       s_num_pages = 0;       /* entries of s_frames in use */
static uint32_t       s_max_pages = 0;
static uint32_t       s_extra_pages = 0;     /* frames on top of the first ones, right now */
static uint8_t*       s_meta_pages = NULL;   /* how many of the 16 frames that each description frame covers are there */
static uint32_t       s_extra_meta = 0;      /* description frames on top of the first ones */
static uint32_t       s_gone_page = 0;       /* first of the list of gone frames, + 1 */
#define FRAME_GONE    0x80000000U
static uint32_t       s_configured_kb = 0;

static int32_t        s_lru_head = -1; /* Most recently used */
static int32_t        s_lru_tail = -1; /* Least recently used */
static int32_t        s_free_next = 0; /* unused blocks: from here */
static int32_t        s_free_end = 0;  /* to here */

static uint8_t*       s_io_buf = NULL;    /* 128 KB staging buffer for multi-sector DMA */
static uint8_t*       s_evict_buf = NULL; /* 16 KB buffer for dirty victim eviction (separate from s_io_buf) */
static uint32_t*      s_dirty_slots = NULL;
static int32_t        s_pin = -1;      /* the holder of the lock works with this block */
static uint32_t       s_ndirty = 0;    /* entries, some of which may be written already */

static kmutex_t       bcache_mutex;
static uint64_t       bcache_hits = 0;
static uint64_t       bcache_misses = 0;
static uint64_t       bcache_ra_sectors = 0;
static uint64_t       bcache_evictions = 0;
static uint64_t       bcache_bypass_sectors = 0;

/* Sequential read-ahead tracking */
static uint32_t       s_last_miss_end = 0;
static uint32_t       s_seq_streak = 0;

static inline bcache_meta_t* meta(int32_t slot) {
    return &s_meta_frames[(uint32_t)slot / META_PER_FRAME][(uint32_t)slot % META_PER_FRAME];
}

static inline uint8_t* slot_data(int32_t slot) {
    return (uint8_t*) P2V((uint64_t)s_frames[(uint32_t)slot >> 3] * FRAME_SIZE) + (((uint32_t)slot & 7U) * BCACHE_BLOCK_SIZE);
}

void bcache_configure_kb(uint32_t kb) {
    if (kb < BCACHE_MIN_KB) kb = BCACHE_MIN_KB;
    if (kb > BCACHE_MAX_KB) kb = BCACHE_MAX_KB;
    /* Round down to 4KB multiple */
    kb &= ~3U;
    s_configured_kb = kb;
}

uint32_t bcache_size_kb(void) {
    return (s_base_pages + s_extra_pages) * (FRAME_SIZE / 1024U);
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
    int32_t p = meta(slot)->lru_prev;
    int32_t n = meta(slot)->lru_next;
    if (p >= 0) meta(p)->lru_next = n;
    else if (s_lru_head == slot) s_lru_head = n;
    if (n >= 0) meta(n)->lru_prev = p;
    else if (s_lru_tail == slot) s_lru_tail = p;
    meta(slot)->lru_prev = -1;
    meta(slot)->lru_next = -1;
}

static void lru_push_head(int32_t slot) {
    meta(slot)->lru_prev = -1;
    meta(slot)->lru_next = s_lru_head;
    if (s_lru_head >= 0) meta(s_lru_head)->lru_prev = slot;
    else s_lru_tail = slot;
    s_lru_head = slot;
}

static void lru_touch(int32_t slot) {
    if (s_lru_head == slot) return;
    lru_remove(slot);
    lru_push_head(slot);
}

static void hash_remove(int32_t slot) {
    uint32_t b = meta(slot)->lba & BCACHE_HASH_MASK;
    int32_t p = meta(slot)->hash_prev;
    int32_t n = meta(slot)->hash_next;
    if (p >= 0) meta(p)->hash_next = n;
    else if (s_hash_head[b] == slot) s_hash_head[b] = n;
    if (n >= 0) meta(n)->hash_prev = p;
    meta(slot)->hash_prev = -1;
    meta(slot)->hash_next = -1;
}

static void hash_insert(int32_t slot) {
    uint32_t b = meta(slot)->lba & BCACHE_HASH_MASK;
    int32_t head = s_hash_head[b];
    meta(slot)->hash_prev = -1;
    meta(slot)->hash_next = head;
    if (head >= 0) meta(head)->hash_prev = slot;
    s_hash_head[b] = slot;
}

static int32_t find_slot(uint32_t lba) {
    uint32_t b = lba & BCACHE_HASH_MASK;
    int32_t cur = s_hash_head[b];
    while (cur >= 0) {
        if (meta(cur)->valid && meta(cur)->lba == lba) {
            return cur;
        }
        cur = meta(cur)->hash_next;
    }
    return -1;
}

/* The entry s_dirty_slots needs: one write call can make up to 63 more blocks dirty after the limit was looked at */
#define DIRTY_SLOTS (DIRTY_MAX + 64U)

/* Takes a frame in, returns the number of its first block or -1 */
static int32_t add_page(uint64_t phys) {
    if (!phys) return -1;
    uint32_t page;
    for (;;) {
        page = s_gone_page ? s_gone_page - 1U : s_num_pages;
        if (page >= s_max_pages) { pmm_free_frame(phys); return -1; }
        if (s_meta_frames[page * 8U / META_PER_FRAME]) break;
        const uint64_t frame = pmm_alloc_frame(); /* this can take frames away from us: look again */
        if (!frame) { pmm_free_frame(phys); return -1; }
        memset(P2V(frame), 0, FRAME_SIZE);
        s_meta_frames[page * 8U / META_PER_FRAME] = (bcache_meta_t*) P2V(frame);
        s_extra_meta++;
    }
    if (s_gone_page) s_gone_page = s_frames[page] & ~FRAME_GONE;
    else s_num_pages++;
    s_frames[page] = (uint32_t)(phys / FRAME_SIZE);
    s_extra_pages++;
    s_meta_pages[page * 8U / META_PER_FRAME]++;
    return (int32_t)(page * 8U);
}

/* The block with this sector becomes the last one to go, and stays where it is until unpin() */
static int32_t find_and_pin(uint32_t lba) {
    const uint64_t f = irq_save();
    const int32_t slot = find_slot(lba);
    if (slot >= 0) {
        lru_touch(slot);
        s_pin = slot;
    }
    irq_restore(f);
    return slot;
}

static inline void unpin(void) { s_pin = -1; }

static int is_cached(uint32_t lba) {
    const uint64_t f = irq_save();
    const int32_t slot = find_slot(lba);
    irq_restore(f);
    return slot >= 0;
}

/* A block from pick_victim() that has its contents by now */
static void enter_block(int32_t slot, uint32_t lba, int dirty) {
    const uint64_t f = irq_save();
    meta(slot)->lba = lba;
    meta(slot)->valid = 1;
    meta(slot)->dirty = (uint8_t)dirty;
    hash_insert(slot);
    lru_push_head(slot);
    unpin();
    irq_restore(f);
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

    const uint32_t first_pages = target_kb / 4U;
    s_max_pages = first_pages;
#if CONFIG_BCACHE_GROW_SHARE
    const uint64_t share = pmm_total_count() / CONFIG_BCACHE_GROW_SHARE;
    if (!s_configured_kb && share > s_max_pages) s_max_pages = share < 1048576U ? (uint32_t)share : 1048576U;
#endif
    s_hash_buckets = CONFIG_BCACHE_BUCKETS;
    while (s_hash_buckets < s_max_pages * 2U) s_hash_buckets *= 2U;

    const size_t meta_bytes = (s_max_pages * 8U / META_PER_FRAME + 1U) * sizeof(bcache_meta_t*);
    s_meta_frames = (bcache_meta_t**) kmalloc(meta_bytes);
    s_frames = (uint32_t*) kmalloc(s_max_pages * sizeof(uint32_t));
    s_meta_pages = (uint8_t*) kmalloc(s_max_pages * 8U / META_PER_FRAME + 1U);
    s_hash_head = (int32_t*) kmalloc(s_hash_buckets * sizeof(int32_t));
    s_io_buf = (uint8_t*) kmalloc(BLKDEV_MAX_SECTORS * BCACHE_BLOCK_SIZE);
    s_evict_buf = (uint8_t*) kmalloc(BCACHE_EVICT_SECTORS * BCACHE_BLOCK_SIZE);
    s_dirty_slots = (uint32_t*) kmalloc(sizeof(uint32_t) * DIRTY_SLOTS);
    if (!s_meta_frames || !s_meta_pages || !s_frames || !s_hash_head || !s_io_buf || !s_evict_buf || !s_dirty_slots) {
        kprintf("[bcache] no memory\n");
        s_io_buf = NULL;
        return;
    }
    memset(s_meta_frames, 0, meta_bytes);
    memset(s_meta_pages, 0, s_max_pages * 8U / META_PER_FRAME + 1U);
    for (uint32_t i = 0; i < s_hash_buckets; i++) s_hash_head[i] = -1;

    s_lru_head = -1;
    s_lru_tail = -1;
    s_num_pages = s_extra_pages = s_gone_page = s_ndirty = 0;
    while (s_num_pages < first_pages && add_page(pmm_alloc_frame()) >= 0) { }
    s_base_pages = s_num_pages;
    s_extra_pages = s_extra_meta = 0;
    s_free_next = 0;
    s_free_end = (int32_t)(s_base_pages * 8U);
    s_last_miss_end = 0;
    s_seq_streak = 0;
    bcache_hits = 0;
    bcache_misses = 0;
    bcache_ra_sectors = 0;

    serial_printf("[bcache] Initialized %u KB, can grow to %u KB (blocks of 512 B, hash=%u buckets, read-ahead enabled)\n",
                  bcache_size_kb(), s_max_pages * 4U, s_hash_buckets);
}

#if CONFIG_BCACHE_GROW_SHARE
uint32_t bcache_reclaimable(void) { return s_extra_pages + s_extra_meta; }

/* The last frame of the 16 that description frame `m` covers is gone */
static int drop_meta(uint32_t m) {
    bcache_meta_t* const all = s_meta_frames[m];
    for (uint32_t k = 0; k < META_PER_FRAME; k++) if (all[k].listed) return 0; /* write_dirty() will look at it */
    s_meta_frames[m] = NULL;
    s_extra_meta--;
    pmm_free_frame(V2P(all));
    return 1;
}

/*
 * Gives back frames whose blocks are all on the disk, those that were not used for the longest time first.
 * pmm.c calls this with interrupts off when frames get short. Returns how many.
 */
uint32_t bcache_reclaim(uint32_t want) {
    if (!s_extra_pages) return 0;
    uint32_t got = 0;
    int32_t slot = s_lru_tail;
    for (uint32_t steps = 0; slot >= 0 && got < want && steps < 65536U; steps++) {
        const uint32_t page = (uint32_t)slot >> 3;
        const int32_t first = (int32_t)(page * 8U);
        int32_t next = meta(slot)->lru_prev;
        int busy = page < s_base_pages || (s_pin >= 0 && (uint32_t)s_pin >> 3 == page) || (s_free_next < s_free_end && (uint32_t)s_free_next >> 3 == page);
#ifndef MYOS_MUTATE_CACHE_DIRTY
        for (int32_t k = first; k < first + 8 && !busy; k++) busy = meta(k)->valid && meta(k)->dirty;
#endif
        if (!busy) {
            while (next >= 0 && (uint32_t)next >> 3 == page) next = meta(next)->lru_prev;
            for (int32_t k = first; k < first + 8; k++) {
                if (!meta(k)->valid) continue;
                hash_remove(k);
                lru_remove(k);
                meta(k)->valid = 0;
            }
            const uint64_t phys = (uint64_t)s_frames[page] * FRAME_SIZE;
            s_frames[page] = FRAME_GONE | s_gone_page;
            s_gone_page = page + 1U;
            s_extra_pages--;
            got++;
            pmm_free_frame(phys);
            if (--s_meta_pages[page * 8U / META_PER_FRAME] == 0) got += (uint32_t)drop_meta(page * 8U / META_PER_FRAME);
        }
        slot = next;
    }
    return got;
}
#endif

/* An unused block, with s_pin on it. enter_block() makes it known. */
static int32_t pick_victim(void) {
    uint64_t f = irq_save();
    if (s_free_next < s_free_end) {
        s_pin = s_free_next++;
        irq_restore(f);
        return s_pin;
    }
#if CONFIG_BCACHE_GROW_SHARE
    if (s_base_pages + s_extra_pages < s_max_pages && pmm_plenty()) {
        const int32_t first = add_page(pmm_alloc_frame_high());
        if (first >= 0) {
            s_free_next = first + 1;
            s_free_end = first + 8;
            s_pin = first;
            irq_restore(f);
            return first;
        }
    }
#endif

    int32_t victim = s_lru_tail;
    s_pin = victim;
    irq_restore(f);
    if (victim < 0) return -1;

    if (meta(victim)->dirty) {
        /* Opportunistically coalesce adjacent dirty blocks starting at victim->lba */
        uint32_t base_lba = meta(victim)->lba;
        int32_t flush_slots[BCACHE_EVICT_SECTORS];
        uint32_t run = 0;
        while (run < BCACHE_EVICT_SECTORS) {
            uint64_t g = irq_save();
            int32_t sl = (run == 0) ? victim : find_slot(base_lba + run);
            irq_restore(g);
            if (sl < 0 || !meta(sl)->dirty) break;
            memcpy(s_evict_buf + run * BCACHE_BLOCK_SIZE, slot_data(sl), BCACHE_BLOCK_SIZE);
            flush_slots[run] = sl;
            run++;
        }
        kmutex_begin_long_op(&bcache_mutex);
        if (blkdev_write(base_lba, run, s_evict_buf) != 0) {
            unpin();
            return -1;
        }
        for (uint32_t k = 0; k < run; k++) {
            meta(flush_slots[k])->dirty = 0;
        }
    }

    f = irq_save();
    hash_remove(victim);
    lru_remove(victim);
    meta(victim)->valid = 0;
    meta(victim)->dirty = 0;
    irq_restore(f);
    bcache_evictions++;
    return victim;
}

static void insert_clean_block(uint32_t lba, const uint8_t* data) {
    int32_t slot = find_and_pin(lba);
    if (slot >= 0) {
        /* Never clobber dirty cached data */
        if (!meta(slot)->dirty) memcpy(slot_data(slot), data, BCACHE_BLOCK_SIZE);
        unpin();
        return;
    }
    slot = pick_victim();
    if (slot < 0) return;
    memcpy(slot_data(slot), data, BCACHE_BLOCK_SIZE);
    enter_block(slot, lba, 0);
}

/* How large a file may be so that all of it is kept: larger ones would push everything else out */
uint32_t bcache_keep_limit(void) {
    return s_max_pages > s_base_pages ? s_max_pages * (FRAME_SIZE / 2U) : 0;
}

int bcache_read_sectors(uint32_t lba, uint32_t count, uint8_t* out) {
    return bcache_read_file(lba, count, out, 0);
}

int bcache_read_file(uint32_t lba, uint32_t count, uint8_t* out, int keep) {
    if (!out || count == 0) return 0;
    if (!s_io_buf) return -1;

    kmutex_lock(&bcache_mutex);

    uint64_t disk_cap = blkdev_capacity_sectors();
    uint32_t max_req  = blkdev_max_sectors();
    if (max_req > BLKDEV_MAX_SECTORS) max_req = BLKDEV_MAX_SECTORS;

    uint32_t i = 0;
    while (i < count) {
        uint32_t cur_lba = lba + i;
        int32_t slot = find_and_pin(cur_lba);
        if (slot >= 0) {
            bcache_hits++;
            memcpy(out + i * BCACHE_BLOCK_SIZE, slot_data(slot), BCACHE_BLOCK_SIZE);
            unpin();
            i++;
            continue;
        }

        /* Count contiguous missing sectors within the caller's request */
        uint32_t miss_cnt = 1;
        while (i + miss_cnt < count && miss_cnt < max_req) {
            if (is_cached(cur_lba + miss_cnt)) break;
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
            if (keep) {
                for (uint32_t k = 0; k < miss_cnt; k++)
                    insert_clean_block(cur_lba + k, out + (i + k) * BCACHE_BLOCK_SIZE);
            }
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
                ra_target = s_seq_streak >= 4U ? 240U : s_seq_streak >= 1U ? 64U : 32U; /* 16-120 KB read-ahead */
            } else if (s_seq_streak >= 2U) {
                ra_target = 16U; /* Modest 8KB read-ahead on ATA PIO */
            }
            uint32_t max_fetch = miss_cnt + ra_target;
            if (max_fetch > max_req) max_fetch = max_req;
            if (cur_lba < disk_cap && (uint64_t)max_fetch > disk_cap - cur_lba) {
                max_fetch = (uint32_t)(disk_cap - cur_lba);
            }
            while (fetch_cnt < max_fetch) {
                if (is_cached(cur_lba + fetch_cnt)) break;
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

/* Puts all that waits into the order of the disk, so that neighbours go out together. The caller holds the lock. */
static void sort_dirty(void) {
    uint32_t ndirty = 0;
    for (uint32_t i = 0; i < s_ndirty; i++) {
        const int32_t slot = (int32_t)s_dirty_slots[i];
        if (meta(slot)->valid && meta(slot)->dirty) s_dirty_slots[ndirty++] = (uint32_t)slot;
        else meta(slot)->listed = 0;
    }
    s_ndirty = ndirty;

    /* Shell sort dirty slots by ascending LBA so adjacent dirty sectors coalesce into 128KB DMA writes */
    for (uint32_t gap = ndirty / 2; gap > 0; gap /= 2) {
        for (uint32_t i = gap; i < ndirty; i++) {
            uint32_t tmp = s_dirty_slots[i];
            uint32_t tmp_lba = meta(tmp)->lba;
            uint32_t j = i;
            while (j >= gap && meta(s_dirty_slots[j - gap])->lba > tmp_lba) {
                s_dirty_slots[j] = s_dirty_slots[j - gap];
                j -= gap;
            }
            s_dirty_slots[j] = tmp;
        }
    }
}

/*
 * Writes the first blocks of the list, each with those that follow it on the disk. Only a few requests, because
 * everybody else waits for the lock meanwhile: all at once took up to four seconds. Returns how many entries of the
 * list are done, or -1 if the disk did not take one.
 */
static int write_some(uint32_t requests) {
    static int32_t run_slots[BLKDEV_MAX_SECTORS];
    uint32_t max_req = blkdev_max_sectors();
    if (max_req > BLKDEV_MAX_SECTORS) max_req = BLKDEV_MAX_SECTORS;
    kmutex_begin_long_op(&bcache_mutex);
    uint32_t done = 0;
    int err = 0;
    for (; done < s_ndirty && requests; done++) {
        const int32_t slot = (int32_t)s_dirty_slots[done];
        if (meta(slot)->valid && meta(slot)->dirty) {
            const uint32_t lba = meta(slot)->lba;
            uint32_t run = 0;
            while (run < max_req) {
                const uint64_t f = irq_save();
                const int32_t next = run ? find_slot(lba + run) : slot;
                irq_restore(f);
                if (next < 0 || !meta(next)->dirty) break;
                memcpy(s_io_buf + run * BCACHE_BLOCK_SIZE, slot_data(next), BCACHE_BLOCK_SIZE);
                run_slots[run++] = next;
            }
            if (blkdev_write(lba, run, s_io_buf) != 0) { /* stays in the list */
                err = 1;
                break;
            }
            for (uint32_t k = 0; k < run; k++) meta(run_slots[k])->dirty = 0;
            requests--;
        }
        meta(slot)->listed = 0;
    }
    s_ndirty -= done;
    for (uint32_t i = 0; i < s_ndirty; i++) s_dirty_slots[i] = s_dirty_slots[i + done];
    return err ? -1 : (int)done;
}

int bcache_write_sectors(uint32_t lba, uint32_t count, const uint8_t* in) {
    if (!in || count == 0) return 0;
    if (!s_io_buf) return -1;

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
            int32_t slot = find_and_pin(lba + i);
            if (slot >= 0) {
                memcpy(slot_data(slot), in + i * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
                meta(slot)->dirty = 0;
                unpin();
            }
        }
        bcache_bypass_sectors += count;
        kmutex_unlock(&bcache_mutex);
        return 0;
    }

    if (s_ndirty >= DIRTY_MAX) {
        write_some(8);
        if (s_ndirty >= DIRTY_MAX) { /* the disk takes nothing any more */
            kmutex_unlock(&bcache_mutex);
            return -1;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t cur_lba = lba + i;
        int32_t slot = find_and_pin(cur_lba);
        const int known = slot >= 0;
        if (!known) {
            slot = pick_victim();
            if (slot < 0) {
                kmutex_unlock(&bcache_mutex);
                return -1;
            }
        }
        memcpy(slot_data(slot), in + i * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
        if (known) {
            meta(slot)->dirty = 1;
            unpin();
        } else {
            enter_block(slot, cur_lba, 1);
        }
        if (!meta(slot)->listed) {
            meta(slot)->listed = 1;
            s_dirty_slots[s_ndirty++] = (uint32_t)slot;
        }
    }
    kmutex_unlock(&bcache_mutex);
    return 0;
}

int bcache_write(uint32_t lba, const uint8_t* in) {
    return bcache_write_sectors(lba, 1, in);
}

extern void fat16_sync_fsinfo(void);

int bcache_sync(void) {
    if (!s_io_buf) return 0;

    fat16_sync_fsinfo();
    int err = 0;
    kmutex_lock(&bcache_mutex);
    sort_dirty();
    /* What gets dirty from now on is behind these in the list and can wait for the next time */
    for (int left = (int)s_ndirty; left > 0 && !err;) {
        const int done = write_some(16);
        if (done < 0) err = -1;
        left = done > 0 ? left - done : 0; /* 0: others have written the rest meanwhile */
        kmutex_unlock(&bcache_mutex);
        /* Let those who wait go first, unless this process is ending: it would not come back */
        process_t* const me = scheduler_is_started() ? scheduler_current() : NULL;
        if (left > 0 && me && me->state == PROC_READY && !me->exiting && !in_interrupt()) scheduler_yield();
        kmutex_lock(&bcache_mutex);
    }
    kmutex_unlock(&bcache_mutex);

    /* Everything is handed over; now the disk makes it permanent, which can take seconds. Without
     * the lock, because otherwise nobody could read a file meanwhile. */
    if (blkdev_flush() != 0) {
        err = -1;
    }
    return err;
}

/* Four bytes of a block, for the table of a FAT, which is read four bytes at a time */
int bcache_read_word(uint32_t lba, uint32_t offset, uint32_t* word) {
    const uint64_t f = irq_save();
    if (s_io_buf) {
        const int32_t slot = find_slot(lba);
        if (slot >= 0) {
            bcache_hits++;
            lru_touch(slot);
            *word = *(const uint32_t*)(slot_data(slot) + offset);
            irq_restore(f);
            return 0;
        }
    }
    irq_restore(f);
    uint8_t buf[BCACHE_BLOCK_SIZE];
    if (bcache_read(lba, buf) != 0) return -1;
    *word = *(const uint32_t*)(buf + offset);
    return 0;
}
