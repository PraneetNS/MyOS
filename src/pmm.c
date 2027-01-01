#include "pmm.h"
#include "config.h"
#include "multiboot2.h"
#include "vga.h"
#include "serial.h"
#include "paging.h"
#include "io.h"
#include "agent.h"
#include "bcache.h"
#include "pagecache.h"

/* Support up to 16GB of physical RAM in x86-64 long mode:
   16GB / 4096 = 4,194,304 frames.
   Bitmap size: 4,194,304 / 8 = 524,288 bytes (512 KB).
*/
#define MAX_SUPPORTED_RAM_BYTES CONFIG_MAX_RAM
#define MAX_FRAMES (MAX_SUPPORTED_RAM_BYTES / FRAME_SIZE)

static uint8_t frame_bitmap[MAX_FRAMES / 8] __attribute__((aligned(8)));
static uint64_t first_free = 0; /* no frame below this one is free */
static uint64_t highest_freed = 0; /* for pmm_alloc_frame_high() */
static uint16_t* frame_refcount = 0;
static uint8_t* frame_owner = 0;
/* The frame belongs to the page cache. An agent is charged for it only while it is mapped somewhere. */
#define OWNER_CACHE 0x80U
_Static_assert(MAX_AGENTS < OWNER_CACHE, "agent IDs must fit in the frame owner table");
static uint32_t cached_in_use = 0; /* frames of the page cache with more than one reference */
static uint64_t highest_frame = 0;
static uint64_t free_frames = 0;
static uint64_t total_usable_frames = 0;

/*
 * The last frames are kept for the kernel: page_fault_out_of_memory() needs page tables
 * to end a process cleanly when nothing else is left. See pmm_set_emergency().
 */
#define PMM_RESERVE 8
static int s_emergency = 0;

/* A count that reached this value is never changed again */
#define REFCOUNT_PINNED UINT16_MAX

extern char kernel_start_phys, kernel_end; /* from linker.ld */

static int frames_left(uint64_t count) {
    return free_frames >= count + (s_emergency ? 0 : PMM_RESERVE);
}

/* Interrupts are off. When frames get short, the block cache gives some back; early, because it cannot always. */
static int frames_available(uint64_t count) {
    if (free_frames < total_usable_frames / 16 + count) {
        const uint32_t want = (uint32_t)count + 64, got = bcache_reclaim(want);
        if (got < want) pagecache_reclaim(want - got);
    }
    return frames_left(count);
}

int pmm_can_allocate(uint64_t count) {
    return free_frames + bcache_reclaimable() + pagecache_reclaimable() >= count + (s_emergency ? 0 : PMM_RESERVE);
}

int pmm_plenty(void) {
    return free_frames > total_usable_frames / 8;
}

void pmm_set_emergency(int on) {
    s_emergency = on;
}

static inline void bitmap_set(uint64_t frame)   { frame_bitmap[frame / 8] |=  (1 << (frame % 8)); }
static inline void bitmap_clear(uint64_t frame) {
    frame_bitmap[frame / 8] &= ~(1 << (frame % 8));
    if (frame < first_free) first_free = frame;
    if (frame > highest_freed) highest_freed = frame;
}
static inline int  bitmap_test(uint64_t frame)  { return frame_bitmap[frame / 8] & (1 << (frame % 8)); }

/* The first free frame from here on, or a number above `last` */
static uint64_t next_free(uint64_t frame, uint64_t last) {
    typedef uint64_t __attribute__((may_alias)) word_t;
    while (frame <= last) {
        uint64_t free_here = ~((const word_t*)frame_bitmap)[frame / 64] & (~0ULL << (frame % 64));
        if (free_here) return (frame & ~63ULL) + (uint64_t)__builtin_ctzll(free_here);
        frame = (frame & ~63ULL) + 64;
    }
    return frame;
}

/* The caller has interrupts off and has checked that there is enough. Returns 0 if there is none up to `last`. */
static uint64_t take_frame(uint64_t last) {
    uint64_t frame = next_free(first_free, last);
    if (frame > last) return 0;
    first_free = frame + 1;
    bitmap_set(frame);
    if (frame_refcount) frame_refcount[frame] = 1;
    free_frames--;
    return frame * FRAME_SIZE;
}

static void mark_region_free(uint64_t base, uint64_t len) {
    uint64_t start_frame = base / FRAME_SIZE;
    uint64_t frame_count = len / FRAME_SIZE;

    for (uint64_t i = 0; i < frame_count; i++) {
        uint64_t frame = start_frame + i;
        if (frame >= MAX_FRAMES) break;
        if (bitmap_test(frame)) {
            bitmap_clear(frame);
            if (frame_refcount) frame_refcount[frame] = 0;
            free_frames++;
            total_usable_frames++;
        }
        if (frame > highest_frame) highest_frame = frame;
    }
}

static void mark_region_used(uint64_t start_frame, uint64_t frame_count) {
    for (uint64_t i = 0; i < frame_count; i++) {
        uint64_t frame = start_frame + i;
        if (frame >= MAX_FRAMES) break;
        if (!bitmap_test(frame)) {
            bitmap_set(frame);
            if (frame_refcount) frame_refcount[frame] = 1;
            if (free_frames > 0) free_frames--;
        } else {
            if (frame_refcount) frame_refcount[frame] = 1;
        }
    }
}

static void mark_region_used_bytes(uint64_t base, uint64_t len) {
    uint64_t start_frame = base / FRAME_SIZE;
    uint64_t end_frame = (base + len + FRAME_SIZE - 1) / FRAME_SIZE;
    if (end_frame > start_frame) {
        mark_region_used(start_frame, end_frame - start_frame);
    }
}

void pmm_init(uint64_t mb_info_addr) {
    frame_refcount = (void*)0;

    /* Start with everything marked used in bitmap */
    for (uint64_t i = 0; i < MAX_FRAMES / 8; i++)
        frame_bitmap[i] = 0xFF;

    free_frames = 0;
    total_usable_frames = 0;
    highest_frame = 0;

    /* Parse Multiboot2 info: u32 total_size, u32 reserved, then stream of tags */
    uint8_t* ptr = mb_info_addr ? (uint8_t*) P2V(mb_info_addr) : NULL;
    uint32_t total_size = ptr ? *(uint32_t*) ptr : 0;
    uint8_t* end = ptr + total_size;
    uint8_t* tag_ptr = ptr + 8;

    uint64_t max_mod_end = 0;
    while (mb_info_addr && tag_ptr < end) {
        struct mb2_tag* tag = (struct mb2_tag*) tag_ptr;
        if (tag->type == MB2_TAG_TYPE_END) break;

        if (tag->type == MB2_TAG_TYPE_MMAP) {
            struct mb2_tag_mmap* mmap = (struct mb2_tag_mmap*) tag;
            uint32_t n_entries = (mmap->size - sizeof(struct mb2_tag_mmap)) / mmap->entry_size;

            for (uint32_t i = 0; i < n_entries; i++) {
                struct mb2_mmap_entry* e =
                    (struct mb2_mmap_entry*)((uint8_t*)mmap->entries + i * mmap->entry_size);
                if (e->type == MB2_MEMORY_AVAILABLE) {
                    uint64_t addr = e->addr;
                    uint64_t len = e->len;
                    if (addr + len > MAX_SUPPORTED_RAM_BYTES) {
                        if (addr >= MAX_SUPPORTED_RAM_BYTES) continue;
                        len = MAX_SUPPORTED_RAM_BYTES - addr;
                    }
                    mark_region_free(addr, len);
                }
            }
        } else if (tag->type == MB2_TAG_TYPE_MODULE) {
            struct mb2_tag_module* mod = (struct mb2_tag_module*) tag;
            if (mod->mod_end > max_mod_end) {
                max_mod_end = mod->mod_end;
            }
        }

        tag_ptr += (tag->size + 7) & ~7u;
    }

    /* Place frame_refcount dynamically in early physical RAM above the kernel image */
    uint64_t kernel_end_phys = KERN_V2P(&kernel_end);
    uint64_t safe_phys = (kernel_end_phys + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);
    if (mb_info_addr >= CONFIG_LOW_RESERVED) {
        uint64_t mb_phys_end = mb_info_addr + total_size;
        if (mb_phys_end > safe_phys) safe_phys = (mb_phys_end + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);
    }
    if (max_mod_end > safe_phys) {
        safe_phys = (max_mod_end + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);
    }

    uint64_t max_tracked_frames = highest_frame + 1;
    if (max_tracked_frames > MAX_FRAMES) max_tracked_frames = MAX_FRAMES;
    uint64_t refcount_bytes = max_tracked_frames * sizeof(uint16_t);

    frame_refcount = (uint16_t*) P2V(safe_phys);
    frame_owner = (uint8_t*) P2V(safe_phys + refcount_bytes);

    /* Initialize refcounts based on bitmap */
    for (uint64_t i = 0; i < max_tracked_frames; i++) {
        frame_refcount[i] = bitmap_test(i) ? 1 : 0;
        frame_owner[i] = 0;
    }

    /* 1. Reserve low memory (BIOS/real-mode/VGA memory). Frame 0 is never handed out: 0 means "none". */
    mark_region_used_bytes(0, CONFIG_LOW_RESERVED);

    /* 2. Reserve kernel image and both frame metadata arrays */
    uint64_t kernel_start = (uint64_t)&kernel_start_phys;
    mark_region_used_bytes(kernel_start, (safe_phys + refcount_bytes + max_tracked_frames) - kernel_start);

    /* 3. Reserve Multiboot2 info structure */
    if (mb_info_addr && total_size > 0) {
        uint64_t mb_info_phys = mb_info_addr;
        mark_region_used_bytes(mb_info_phys, total_size);
    }

    /* 4. Reserve Multiboot2 modules */
    tag_ptr = ptr + 8;
    while (mb_info_addr && tag_ptr < end) {
        struct mb2_tag* tag = (struct mb2_tag*) tag_ptr;
        if (tag->type == MB2_TAG_TYPE_END) break;

        if (tag->type == MB2_TAG_TYPE_MODULE) {
            struct mb2_tag_module* mod = (struct mb2_tag_module*) tag;
            if (mod->mod_end > mod->mod_start) {
                mark_region_used_bytes(mod->mod_start, mod->mod_end - mod->mod_start);
            }
        }
        tag_ptr += (tag->size + 7) & ~7u;
    }

    kprintf("[pmm] Total RAM: %u MB (%u frames), Free RAM: %u MB (%u frames)\n",
            (unsigned int)((total_usable_frames * 4) / 1024), (unsigned int)total_usable_frames,
            (unsigned int)((free_frames * 4) / 1024), (unsigned int)free_frames);
}

uint64_t pmm_alloc_frame(void) {
    uint64_t flags = irq_save();
    if (!frames_available(1)) {
        irq_restore(flags);
        return 0;
    }
    uint64_t phys = take_frame(highest_frame);
    irq_restore(flags);
    return phys;
}

/* From the upper end, for the block cache: so that it does not break up the lower part, where large pieces are cut */
uint64_t pmm_alloc_frame_high(void) {
    static uint64_t hint; /* no frame above this one is free, except those given back meanwhile */
    typedef uint64_t __attribute__((may_alias)) word_t;
    uint64_t flags = irq_save();
    if (!frames_left(1)) {
        irq_restore(flags);
        return 0;
    }
    if (highest_freed > hint) hint = highest_freed;
    highest_freed = 0;
    for (int again = 0; again < 2; again++, hint = highest_frame) {
        for (uint64_t w = hint / 64 + 1; w-- > 0;) {
            const uint64_t free_here = ~((const word_t*)frame_bitmap)[w];
            if (!free_here) continue;
            const uint64_t frame = w * 64 + 63 - (uint64_t)__builtin_clzll(free_here);
            if (frame > highest_frame) continue;
            hint = frame;
            bitmap_set(frame);
            if (frame_refcount) frame_refcount[frame] = 1;
            free_frames--;
            irq_restore(flags);
            return frame * FRAME_SIZE;
        }
    }
    irq_restore(flags);
    return 0;
}

uint64_t pmm_alloc_agent_frame(int agent_id, const char* detail) {
    if (agent_id <= 0) return pmm_alloc_frame();
    uint64_t flags = irq_save();
    if (!agent_try_charge_mem(agent_id, 1, detail)) {
        irq_restore(flags);
        return 0;
    }
    uint64_t frame = pmm_alloc_frame();
    if (frame) {
        frame_owner[frame / FRAME_SIZE] = (uint8_t)agent_id;
    } else {
        agent_uncharge_mem(agent_id, 1);
    }
    irq_restore(flags);
    return frame;
}

int pmm_frame_agent_id(uint64_t phys_addr) {
    uint64_t index = phys_addr / FRAME_SIZE;
    return frame_owner && index <= highest_frame ? (int)(frame_owner[index] & ~OWNER_CACHE) : 0;
}

/* Allocate a frame strictly below 4GB (0x100000000) for legacy 32-bit DMA (virtio-net, ATA) */
uint64_t pmm_alloc_frame_low(void) {
    uint64_t flags = irq_save();
    if (!frames_available(1)) {
        irq_restore(flags);
        return 0;
    }
    uint64_t limit_frame = (4ULL * 1024ULL * 1024ULL * 1024ULL) / FRAME_SIZE;
    if (limit_frame > highest_frame) limit_frame = highest_frame;

    uint64_t phys = take_frame(limit_frame);
    irq_restore(flags);
    return phys;
}

static uint64_t find_contiguous(size_t count) {
    uint64_t flags = irq_save();
    if (!frames_available(count)) {
        irq_restore(flags);
        return 0;
    }

    uint64_t consecutive = 0;
    uint64_t start_frame = 0;

    for (uint64_t frame = next_free(first_free, highest_frame); frame <= highest_frame; frame++) {
        if (!bitmap_test(frame)) {
            if (consecutive == 0) {
                start_frame = frame;
            }
            consecutive++;
            if (consecutive == count) {
                for (size_t i = 0; i < count; i++) {
                    bitmap_set(start_frame + i);
                    if (frame_refcount) frame_refcount[start_frame + i] = 1;
                }
                free_frames -= count;
                irq_restore(flags);
                return start_frame * FRAME_SIZE;
            }
        } else {
            consecutive = 0;
            frame = next_free(frame, highest_frame) - 1;
        }
    }
    irq_restore(flags);
    return 0;
}

uint64_t pmm_alloc_contiguous_frames(size_t count) {
    if (count == 0) return 0;
    if (count == 1) return pmm_alloc_frame();
    uint64_t phys = find_contiguous(count);
    if (!phys && (bcache_reclaimable() || pagecache_reclaimable())) { /* perhaps a cache is in the way */
        uint64_t flags = irq_save();
        bcache_reclaim(UINT32_MAX);
        pagecache_reclaim(UINT32_MAX);
        irq_restore(flags);
        phys = find_contiguous(count);
    }
    return phys;
}

void pmm_free_contiguous_frames(uint64_t phys_addr, size_t count) {
    for (size_t i = 0; i < count; i++) {
        pmm_unref(phys_addr + i * FRAME_SIZE);
    }
}

void pmm_ref(uint64_t phys_addr) {
    uint64_t flags = irq_save();
    uint64_t frame = phys_addr / FRAME_SIZE;
    if (frame < MAX_FRAMES && frame_refcount && frame_refcount[frame] != REFCOUNT_PINNED) {
        if (++frame_refcount[frame] == 2 && (frame_owner[frame] & OWNER_CACHE)) cached_in_use++;
    }
    irq_restore(flags);
}

void pmm_pin(uint64_t phys_addr) {
    if (frame_refcount && phys_addr / FRAME_SIZE <= highest_frame)
        frame_refcount[phys_addr / FRAME_SIZE] = REFCOUNT_PINNED;
}

void pmm_unref(uint64_t phys_addr) {
    uint64_t flags = irq_save();
    uint64_t frame = phys_addr / FRAME_SIZE;
    if (frame >= MAX_FRAMES || !frame_refcount || frame_refcount[frame] == REFCOUNT_PINNED) {
        irq_restore(flags);
        return;
    }

    if (frame_refcount[frame] == 0) {
        irq_restore(flags);
        serial_printf("[pmm] ASSERTION FAILED: unref on frame 0x%lx with refcount 0\n", (unsigned long)phys_addr);
        return;
    }

    frame_refcount[frame]--;
    if (frame_refcount[frame] == 1 && (frame_owner[frame] & OWNER_CACHE)) {
        cached_in_use--;
        const int agent = (int)(frame_owner[frame] & ~OWNER_CACHE);
        if (agent) agent_uncharge_mem(agent, 1);
        frame_owner[frame] = OWNER_CACHE;
    }
    if (frame_refcount[frame] == 0) {
        if (frame_owner[frame]) {
            agent_uncharge_mem(frame_owner[frame], 1);
            frame_owner[frame] = 0;
        }
        bitmap_clear(frame);
        free_frames++;
    }
    irq_restore(flags);
}

/* For the page cache. It has the only reference to the frame. */
void pmm_cache(uint64_t phys_addr) {
    frame_owner[phys_addr / FRAME_SIZE] = OWNER_CACHE;
}

/* The page cache lets go of the frame; whoever has mapped it keeps it, and stays charged */
void pmm_uncache(uint64_t phys_addr) {
    uint64_t flags = irq_save();
    const uint64_t frame = phys_addr / FRAME_SIZE;
    if (frame_refcount[frame] > 1) cached_in_use--;
    frame_owner[frame] &= (uint8_t)~OWNER_CACHE;
    irq_restore(flags);
}

/* An agent maps a frame of the page cache. 0: its memory budget does not allow it. The first one pays. */
int pmm_charge_cached(uint64_t phys_addr, int agent_id) {
    uint64_t flags = irq_save();
    uint8_t* owner = &frame_owner[phys_addr / FRAME_SIZE];
    int ok = 1;
#ifndef MYOS_MUTATE_MEM_CACHED
    if (agent_id > 0 && *owner == OWNER_CACHE) {
        ok = agent_try_charge_mem(agent_id, 1, "memory: mapped file page");
        if (ok) *owner = (uint8_t)(OWNER_CACHE | (uint32_t)agent_id);
    }
#endif
    irq_restore(flags);
    return ok;
}

uint32_t pmm_cached_in_use(void) { return cached_in_use; }

void pmm_free_frame(uint64_t phys_addr) {
    pmm_unref(phys_addr);
}

uint16_t pmm_refcount(uint64_t phys_addr) {
    uint64_t frame = phys_addr / FRAME_SIZE;
    if (frame >= MAX_FRAMES || !frame_refcount) return 0;
    return frame_refcount[frame];
}

uint64_t pmm_free_count(void) {
    return free_frames;
}

/* What programs can get: with the frames that the block cache would give back */
uint64_t pmm_free_frame_count(void) {
    return free_frames + bcache_reclaimable() + pagecache_reclaimable();
}

uint64_t pmm_total_count(void) {
    return total_usable_frames;
}

int pmm_is_ram(uint64_t phys_addr) {
    uint64_t frame = phys_addr / FRAME_SIZE;
    if (frame > highest_frame) return 0;
    return 1;
}
