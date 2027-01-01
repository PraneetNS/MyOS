#ifndef PAGECACHE_H
#define PAGECACHE_H

/*
 * Contents of files in memory, one frame per 4 KB, found by file and position. read, write and shared
 * mappings all use the same frame. So far MyFS uses it; see docs/myfs.md.
 *
 * Who may do what:
 *  - Only the holder of the file system's lock adds, changes or drops pages.
 *  - pmm.c takes clean pages back at any moment, also in the middle of other work, and from programs if it must. So a page_t is
 *    good only with interrupts off, or while it is dirty and the lock is held.
 *  - A frame from pc_get() carries a reference and can be read without the lock.
 */

#include <stdint.h>

#if defined(MYOS_TINY)
static inline uint32_t pagecache_reclaim(uint32_t want) { (void)want; return 0; }
static inline uint32_t pagecache_reclaimable(void) { return 0; }
static inline void pagecache_reclaim_agent(int agent_id) { (void)agent_id; }
#else

struct pc_file;

typedef struct page {
    struct page* hash_next;
    struct page *lru_prev, *lru_next;
    struct page *file_prev, *file_next;     /* all pages of the file */
    struct page *dirty_prev, *dirty_next;   /* those that are not on the disk */
    struct pc_file* file;
    uint32_t index;
    uint32_t frame;
    uint32_t dirty;
} page_t;

typedef struct pc_file {
    page_t *pages, *dirty;
    uint32_t count, dirty_count;
} pc_file_t;

/* A frame with a reference for the caller (pmm_unref), or 0 */
uint64_t pc_get(pc_file_t* f, uint32_t index);
/* Is it there and dirty? */
int pc_is_dirty(pc_file_t* f, uint32_t index);
/* A frame for a new page, not yet visible; 0 if memory is short */
uint64_t pc_new_frame(void);
/* Makes the frame visible and takes over its reference. 0: done, or -ENOMEM, and the frame is freed */
int pc_add(pc_file_t* f, uint32_t index, uint64_t phys);
/* 1 if it was clean. The page must be there: the caller holds a reference from pc_get(). */
int pc_mark_dirty(pc_file_t* f, uint32_t index);
void pc_sort_dirty(pc_file_t* f);
/* Takes the first dirty page off the list and copies it. `protect` runs before the copy, with interrupts off:
 * it must see to it that programs cannot change the page unnoticed any more. 0: there is none */
int pc_clean_first(pc_file_t* f, uint32_t want_index, int any, uint8_t* out, uint32_t* index,
                   void (*protect)(pc_file_t* f, uint32_t index, uint64_t phys));
/* Drops all pages from `first` on. `unmap` runs for each that is used elsewhere. */
void pc_drop(pc_file_t* f, uint32_t first, void (*unmap)(pc_file_t* f, uint32_t index, uint64_t phys));

/* `unmap` takes a page away from all programs that have it in a shared mapping */
void pagecache_init(void (*unmap)(pc_file_t* f, uint32_t index, uint64_t phys));
uint32_t pagecache_reclaim(uint32_t want);      /* give up to this many frames back; interrupts are off */
uint32_t pagecache_reclaimable(void);
/* The agent is gone. What it paid for may still be mapped by others: nobody pays for that any more. */
void pagecache_reclaim_agent(int agent_id);
void pagecache_stats(uint32_t* pages, uint32_t* dirty);
#endif
#endif
