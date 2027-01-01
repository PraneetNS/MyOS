/* See pagecache.h. The lists are touched only with interrupts off. */
#include "../pagecache.h"
#include "../errno.h"
#include "../futex.h"
#include "../io.h"
#include "../kheap.h"
#include "../paging.h"
#include "../pmm.h"
#include <string.h>

#define MIN_PAGES 32U       /* so many it may have even when memory is short */

static page_t** s_hash;
static uint32_t s_buckets;      /* a power of two */
static page_t* s_free;          /* descriptions without a page. Their frames are not given back: 1 for 46 pages */
static page_t s_lru = { .lru_prev = &s_lru, .lru_next = &s_lru };   /* next: the newest */
static uint32_t s_pages, s_dirty;

static page_t** bucket(const pc_file_t* f, uint32_t index) {
    const uint64_t h = ((uint64_t)(uintptr_t)f >> 4) * 0x9E3779B97F4A7C15ULL + index;
    return &s_hash[(h ^ h >> 29) & (s_buckets - 1)];
}

static page_t* find(const pc_file_t* f, uint32_t index) {
    if (!s_hash) return 0;
    page_t* p = *bucket(f, index);
    while (p && (p->file != f || p->index != index)) p = p->hash_next;
    return p;
}

static uint64_t phys_of(const page_t* p) { return (uint64_t)p->frame * FRAME_SIZE; }

static void lru_del(page_t* p) {
    p->lru_prev->lru_next = p->lru_next;
    p->lru_next->lru_prev = p->lru_prev;
}

static void lru_front(page_t* p) {
    p->lru_next = s_lru.lru_next;
    p->lru_prev = &s_lru;
    s_lru.lru_next->lru_prev = p;
    s_lru.lru_next = p;
}

static void clear_dirty(page_t* p) {
    if (!p->dirty) return;
    if (p->dirty_prev) p->dirty_prev->dirty_next = p->dirty_next;
    else p->file->dirty = p->dirty_next;
    if (p->dirty_next) p->dirty_next->dirty_prev = p->dirty_prev;
    p->dirty = 0;
    p->file->dirty_count--;
    s_dirty--;
}

static void forget(page_t* p) {
    clear_dirty(p);
    page_t** at = bucket(p->file, p->index);
    while (*at != p) at = &(*at)->hash_next;
    *at = p->hash_next;
    lru_del(p);
    if (p->file_prev) p->file_prev->file_next = p->file_next;
    else p->file->pages = p->file_next;
    if (p->file_next) p->file_next->file_prev = p->file_prev;
    p->file->count--;
    s_pages--;
    pmm_uncache(phys_of(p));
    pmm_unref(phys_of(p));
    p->hash_next = s_free;
    s_free = p;
}

uint64_t pc_get(pc_file_t* f, uint32_t index) {
    const uint64_t flags = irq_save();
    page_t* p = find(f, index);
    uint64_t phys = 0;
    if (p) {
        lru_del(p);
        lru_front(p);
        phys = phys_of(p);
        pmm_ref(phys);
    }
    irq_restore(flags);
    return phys;
}

int pc_is_dirty(pc_file_t* f, uint32_t index) {
    const uint64_t flags = irq_save();
    const page_t* p = find(f, index);
    const int dirty = p && p->dirty;
    irq_restore(flags);
    return dirty;
}

/* At the first page: the table, as large as the memory suggests */
static int prepare(void) {
    if (s_hash) return 1;
    uint32_t n = 64;
    while (n < 65536 && n * 8ULL < pmm_total_count()) n *= 2;
    for (; n >= 64; n /= 2) {
        page_t** table = kmalloc(n * sizeof(*table));
        if (!table) continue;
        memset(table, 0, n * sizeof(*table));
        const uint64_t flags = irq_save();
        if (!s_hash) {
            s_buckets = n;
            s_hash = table;
            table = 0;
        }
        irq_restore(flags);
        kfree(table);
        return 1;
    }
    return 0;
}

uint64_t pc_new_frame(void) {
    if (!prepare()) return 0;
    const uint64_t flags = irq_save();
    /* When memory is no longer plentiful, a new page takes the place of an old one */
    uint64_t phys = 0;
    if (pmm_plenty() || s_pages < MIN_PAGES || pagecache_reclaim(32)) phys = pmm_alloc_frame_high();
    irq_restore(flags);
    return phys;
}

int pc_add(pc_file_t* f, uint32_t index, uint64_t phys) {
    uint64_t flags = irq_save();
    if (!s_free) {
        const uint64_t more = pmm_alloc_frame_high();
        if (more) {
            page_t* p = P2V(more);
            memset(p, 0, FRAME_SIZE);
            for (uint32_t i = 0; i < FRAME_SIZE / sizeof(page_t); i++) {
                p[i].hash_next = s_free;
                s_free = &p[i];
            }
        }
    }
    page_t* p = s_free;
    if (!p) {
        irq_restore(flags);
        pmm_unref(phys);
        return -ENOMEM;
    }
    s_free = p->hash_next;
    memset(p, 0, sizeof(*p));
    p->file = f;
    p->index = index;
    p->frame = (uint32_t)(phys / FRAME_SIZE);
    page_t** at = bucket(f, index);
    p->hash_next = *at;
    *at = p;
    lru_front(p);
    p->file_next = f->pages;
    if (f->pages) f->pages->file_prev = p;
    f->pages = p;
    f->count++;
    s_pages++;
    pmm_cache(phys);
    irq_restore(flags);
    return 0;
}

int pc_mark_dirty(pc_file_t* f, uint32_t index) {
    const uint64_t flags = irq_save();
    page_t* p = find(f, index);
    const int was_clean = p && !p->dirty;
    if (was_clean) {
        p->dirty = 1;
        p->dirty_prev = 0;
        p->dirty_next = f->dirty;
        if (f->dirty) f->dirty->dirty_prev = p;
        f->dirty = p;
        f->dirty_count++;
        s_dirty++;
    }
    irq_restore(flags);
    return was_clean;
}

/* Merge sort by position, without memory. Dirty pages are not taken away, and the lock is held. */
void pc_sort_dirty(pc_file_t* f) {
    page_t* list = f->dirty;
    for (uint32_t width = 1;; width *= 2) {
        page_t *rest = list, *tail = 0;
        uint32_t merges = 0;
        list = 0;
        while (rest) {
            page_t *a = rest, *b = rest;
            uint32_t na = 0, nb = width;
            while (b && na < width) b = b->dirty_next, na++;
            merges++;
            while (na > 0 || (nb > 0 && b)) {
                page_t* p;
                if (na > 0 && (nb == 0 || !b || a->index <= b->index)) p = a, a = a->dirty_next, na--;
                else p = b, b = b->dirty_next, nb--;
                if (tail) tail->dirty_next = p;
                else list = p;
                tail = p;
            }
            rest = b;
        }
        if (tail) tail->dirty_next = 0;
        if (merges <= 1) break;
    }
    page_t* before = 0;
    for (page_t* p = list; p; p = p->dirty_next) {
        p->dirty_prev = before;
        before = p;
    }
    f->dirty = list;
}

int pc_clean_first(pc_file_t* f, uint32_t want_index, int any, uint8_t* out, uint32_t* index,
                   void (*protect)(pc_file_t* f, uint32_t index, uint64_t phys)) {
    const uint64_t flags = irq_save();
    page_t* p = f->dirty;
    const int found = p && (any || p->index == want_index);
    if (found) {
        const uint64_t phys = phys_of(p);
        *index = p->index;
        clear_dirty(p);
#ifndef MYOS_MUTATE_MMAP_LOST
        if (pmm_refcount(phys) > 1) protect(f, p->index, phys);
#endif
        memcpy(out, P2V(phys), FRAME_SIZE);
    }
    irq_restore(flags);
    return found;
}

void pc_drop(pc_file_t* f, uint32_t first, void (*unmap)(pc_file_t* f, uint32_t index, uint64_t phys)) {
    for (;;) {
        uint64_t flags = irq_save();
        page_t* p = f->pages;
        /* The list can change while interrupts are on, so after some steps it starts again at the front */
        uint32_t dropped = 0;
        while (p && dropped < 64) {
            page_t* next = p->file_next;
            if (p->index >= first) {
                if (pmm_refcount(phys_of(p)) > 1) unmap(f, p->index, phys_of(p));
                forget(p);
                dropped++;
            }
            p = next;
        }
        irq_restore(flags);
        if (dropped < 64) return;
    }
}

static void (*s_unmap)(pc_file_t* f, uint32_t index, uint64_t phys);

void pagecache_init(void (*unmap)(pc_file_t* f, uint32_t index, uint64_t phys)) { s_unmap = unmap; }

/* Programs that wait for each other find the page by its address */
static int must_stay(uint64_t phys) {
#ifdef MYOS_MUTATE_PAGE_FUTEX
    (void)phys;
    return 0;
#else
    return futex_waits_in(phys);
#endif
}

/* The oldest clean pages, also those that programs have mapped: they get them back from the disk when they touch them
 * again. So a mapping can be larger than the memory. Taking unmapped pages first would be wrong: these are the ones
 * that were just read ahead. */
uint32_t pagecache_reclaim(uint32_t want) {
    uint32_t got = 0;
    page_t* p = s_lru.lru_prev;
    for (uint32_t steps = 0; p != &s_lru && got < want && steps < 65536U; steps++) {
        page_t* before = p->lru_prev;
        const uint64_t phys = phys_of(p);
#ifndef MYOS_MUTATE_PAGE_DIRTY
        if (p->dirty) {
            p = before;
            continue;
        }
#endif
        if (pmm_refcount(phys) > 1 && s_unmap && !must_stay(phys)) s_unmap(p->file, p->index, phys);
        if (pmm_refcount(phys) == 1) { /* else somebody is reading from it */
            forget(p);
            got++;
        }
        p = before;
    }
    return got;
}

uint32_t pagecache_reclaimable(void) { return s_pages - s_dirty; }

void pagecache_reclaim_agent(int agent_id) {
    const uint64_t flags = irq_save();
    for (page_t* p = s_lru.lru_next; p != &s_lru; p = p->lru_next) pmm_forgive_cached(phys_of(p), agent_id);
    irq_restore(flags);
}

void pagecache_stats(uint32_t* pages, uint32_t* dirty) {
    *pages = s_pages;
    *dirty = s_dirty;
}
