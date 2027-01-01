#include "kheap.h"
#include "config.h"
#include "pmm.h"
#include "paging.h"
#include "vga.h"
#include "serial.h"
#include "io.h"
#include "idt.h"
#include "process.h"
#include "scheduler.h"
#include <stdint.h>
#include <stddef.h>

#define KHEAP_MAGIC_HEAD  0xDEADBEEFu
#define KHEAP_MAGIC_TAIL  0xCAFEBABEu
#define KHEAP_FOOTER_SIZE 16
#define KHEAP_CHUNK_MIN   CONFIG_KHEAP_CHUNK  /* minimum chunk size */

static uint64_t g_kheap_max_kmalloc_cycles = 0;
static uint64_t g_kheap_max_kfree_cycles = 0;

uint64_t kheap_get_max_kmalloc_cycles(void) { return g_kheap_max_kmalloc_cycles; }
uint64_t kheap_get_max_kfree_cycles(void) { return g_kheap_max_kfree_cycles; }

typedef struct block_header {
    uint32_t magic;             /* 0xDEADBEEF */
    uint32_t free;              /* 1 if free, 0 if allocated */
    size_t size;                /* usable capacity of block (bytes, multiple of 16) */
    size_t req_size;            /* requested size */
    struct block_header* next;  /* next block in heap */
    struct block_header* prev;  /* prev block in heap */
    uint64_t _pad;              /* pad to 48 bytes (multiple of 16) for 16-byte alignment */
} block_header_t;

static block_header_t* heap_head = 0;
static block_header_t* heap_tail = 0;

/*
 * Free blocks are also in lists by size: up to 1 KB one list for each multiple of 16, above that four for each
 * doubling. The links are in the free memory itself, which is never smaller than they are.
 */
#define SMALL_BINS 64
#define BINS 128
typedef struct { block_header_t* next; block_header_t* prev; } bin_links_t;
static block_header_t* s_bins[BINS];
static uint64_t s_bins_used[BINS / 64];
static uint32_t s_last_steps; /* blocks looked at by the last kmalloc, for the tests */

static inline bin_links_t* links(block_header_t* block) { return (bin_links_t*)(block + 1); }

static unsigned bin_of(size_t size) {
    if (size <= SMALL_BINS * 16) return (unsigned)(size / 16) - (size >= 16);
    unsigned top = 63U - (unsigned)__builtin_clzll(size); /* 10 and up */
    unsigned bin = SMALL_BINS + (top - 10) * 4 + (unsigned)((size >> (top - 2)) & 3);
    return bin < BINS ? bin : BINS - 1;
}

static void kheap_panic(const char* msg, void* ptr, uint64_t val1, uint64_t val2) {
    void* ra0 = __builtin_return_address(0);
    kprintf("\n*** KERNEL PANIC [kheap]: %s (ptr=%p, 0x%lx vs 0x%lx, ra0=%p) ***\nSystem halted.\n",
            msg, ptr, (unsigned long)val1, (unsigned long)val2, ra0);
    serial_printf("\n*** KERNEL PANIC [kheap]: %s (ptr=%p, 0x%lx vs 0x%lx, ra0=%p) ***\nSystem halted.\n",
                  msg, ptr, (unsigned long)val1, (unsigned long)val2, ra0);
    asm volatile ("cli");
    for (;;) asm volatile ("hlt");
}

static void kheap_verify_block(block_header_t* block) {
    if (!block) return;
    if (block->magic != KHEAP_MAGIC_HEAD) {
        kheap_panic("corrupted block header magic", block, block->magic, KHEAP_MAGIC_HEAD);
    }
    if (block->next && (uintptr_t)block->next < PHYSMAP_BASE) {
        serial_printf("\n[kheap] CORRUPTED NEXT: block=%p next=%p size=%lu req=%lu free=%u\n",
                      block, block->next, (unsigned long)block->size, (unsigned long)block->req_size, block->free);
        uint8_t* p = (uint8_t*)block;
        for (int r = 0; r < 96; r += 16) {
            serial_printf("  +%02x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
                          r, p[r], p[r+1], p[r+2], p[r+3], p[r+4], p[r+5], p[r+6], p[r+7],
                          p[r+8], p[r+9], p[r+10], p[r+11], p[r+12], p[r+13], p[r+14], p[r+15]);
        }
        kheap_panic("corrupted block->next pointer", block, (uint64_t)block->next, PHYSMAP_BASE);
    }
    if (block->prev && (uintptr_t)block->prev < PHYSMAP_BASE) {
        serial_printf("\n[kheap] CORRUPTED PREV: block=%p prev=%p size=%lu req=%lu free=%u\n",
                      block, block->prev, (unsigned long)block->size, (unsigned long)block->req_size, block->free);
        kheap_panic("corrupted block->prev pointer", block, (uint64_t)block->prev, PHYSMAP_BASE);
    }
    if (!block->free) {
        uint32_t* tail = (uint32_t*)((uint8_t*)block + sizeof(block_header_t) + block->size);
        if (*tail != KHEAP_MAGIC_TAIL) {
            serial_printf("\n[kheap] CORRUPTED TAIL: block=%p req_size=%lu size=%lu tail_ptr=%p *tail=0x%x\n",
                          block, (unsigned long)block->req_size, (unsigned long)block->size, tail, *tail);
            uint8_t* p = (uint8_t*)block;
            int total = (int)(sizeof(block_header_t) + block->size + 32);
            if (total > 256) total = 256;
            for (int r = 0; r < total; r += 16) {
                serial_printf("  +%04x (%p): %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
                              r, p + r,
                              p[r+0], p[r+1], p[r+2], p[r+3], p[r+4], p[r+5], p[r+6], p[r+7],
                              p[r+8], p[r+9], p[r+10], p[r+11], p[r+12], p[r+13], p[r+14], p[r+15]);
            }
            kheap_panic("heap buffer overflow (tail canary corrupted)", block, *tail, KHEAP_MAGIC_TAIL);
        }
    }
}

static void bin_add(block_header_t* block) {
    const unsigned bin = bin_of(block->size);
    links(block)->prev = 0;
    links(block)->next = s_bins[bin];
    if (s_bins[bin]) links(s_bins[bin])->prev = block;
    s_bins[bin] = block;
    s_bins_used[bin / 64] |= 1ULL << (bin % 64);
}

/* What the links point to has to be a free block that points back. If not, somebody wrote to freed memory. */
static void bin_remove(block_header_t* block) {
    const unsigned bin = bin_of(block->size);
    block_header_t* const next = links(block)->next;
    block_header_t* const prev = links(block)->prev;
    if ((next && ((uintptr_t)next < PHYSMAP_BASE || !next->free || links(next)->prev != block)) ||
        (prev ? (uintptr_t)prev < PHYSMAP_BASE || !prev->free || links(prev)->next != block : s_bins[bin] != block)) {
        kheap_panic("write to freed memory (list of free blocks corrupted)", block, (uint64_t)next, (uint64_t)prev);
    }
    if (next) links(next)->prev = prev;
    if (prev) links(prev)->next = next;
    else s_bins[bin] = next;
    if (!s_bins[bin]) s_bins_used[bin / 64] &= ~(1ULL << (bin % 64));
}

/* A free block that is large enough, or 0 */
static block_header_t* bin_find(size_t size) {
    unsigned bin = bin_of(size);
    s_last_steps = 0;
    for (block_header_t* block = s_bins[bin]; block; block = links(block)->next) {
        s_last_steps++;
        if ((uintptr_t)block < PHYSMAP_BASE) kheap_panic("write to freed memory (link corrupted)", block, bin, 0);
        kheap_verify_block(block);
        if (block->size >= size) return block;
    }
    for (bin++; bin < BINS; bin = (bin / 64 + 1) * 64) { /* anything in the next lists is large enough */
        const uint64_t used = s_bins_used[bin / 64] & (~0ULL << (bin % 64));
        if (used) {
            s_last_steps++;
            return s_bins[(bin / 64) * 64 + (unsigned)__builtin_ctzll(used)];
        }
    }
    return 0;
}

/* The new block is in the lists when this returns */
static block_header_t* kheap_expand(size_t size) {
    block_header_t* const last = heap_tail;
    size_t needed = sizeof(block_header_t) + size + KHEAP_FOOTER_SIZE;
    size_t chunk_size = (needed > KHEAP_CHUNK_MIN) ? needed : KHEAP_CHUNK_MIN;
    chunk_size = (chunk_size + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);

    size_t num_frames = chunk_size / FRAME_SIZE;
    uint64_t phys = pmm_alloc_contiguous_frames(num_frames);
    if (!phys && chunk_size > needed) {
        num_frames = (needed + FRAME_SIZE - 1) / FRAME_SIZE;
        phys = pmm_alloc_contiguous_frames(num_frames);
    }
    if (!phys) {
        return 0;
    }

    block_header_t* new_block = (block_header_t*) P2V(phys);
    new_block->magic = KHEAP_MAGIC_HEAD;
    new_block->size = (num_frames * FRAME_SIZE) - sizeof(block_header_t) - KHEAP_FOOTER_SIZE;
    new_block->req_size = 0;
    new_block->free = 1;
    new_block->next = 0;
    new_block->prev = last;

    if (last) {
        last->next = new_block;
        uint8_t* last_end = (uint8_t*)last + sizeof(block_header_t) + last->size + KHEAP_FOOTER_SIZE;
        if (last_end == (uint8_t*)new_block && last->free) {
            bin_remove(last);
            last->size += sizeof(block_header_t) + new_block->size + KHEAP_FOOTER_SIZE;
            last->next = 0;
            bin_add(last);
            return last;
        }
    } else {
        heap_head = new_block;
    }
    heap_tail = new_block;
    bin_add(new_block);

    return new_block;
}

void kheap_init(void) {
    heap_head = heap_tail = 0;
    memset(s_bins, 0, sizeof(s_bins));
    memset(s_bins_used, 0, sizeof(s_bins_used));
    /* Pre-allocate initial heap sized to RAM (2MB on >=128MB, 1MB on 64MB) so bcache + daemon sockets + execve pool don't trigger mid-test chunk expansion */
    size_t init_chunks = CONFIG_KHEAP_INITIAL;
    kheap_expand(init_chunks * KHEAP_CHUNK_MIN);
    terminal_writestring("[ok] Kernel heap initialized (dynamic, direct-map)\n");

#if KHEAP_DEBUG
    kheap_selftest();
#endif
}

static void* kheap_allocate_from_block(block_header_t* block, size_t size, uint64_t t0, uint64_t flags) {
    bin_remove(block);
    size_t min_split = sizeof(block_header_t) + 16 + KHEAP_FOOTER_SIZE;
    if (block->size >= size + min_split) {
        block_header_t* remainder =
            (block_header_t*)((uint8_t*)block + sizeof(block_header_t) + size + KHEAP_FOOTER_SIZE);
        remainder->magic = KHEAP_MAGIC_HEAD;
        remainder->size = block->size - size - sizeof(block_header_t) - KHEAP_FOOTER_SIZE;
        remainder->req_size = 0;
        remainder->free = 1;
        remainder->next = block->next;
        remainder->prev = block;
        if (remainder->next) {
            remainder->next->prev = remainder;
        } else {
            heap_tail = remainder;
        }
        block->next = remainder;
        block->size = size;
        bin_add(remainder);
    }

    block->free = 0;
    block->req_size = size;
    uint32_t* tail = (uint32_t*)((uint8_t*)block + sizeof(block_header_t) + block->size);
    *tail = KHEAP_MAGIC_TAIL;
    uint64_t dt = rdtsc_cycles() - t0;
    if (dt > g_kheap_max_kmalloc_cycles) {
        g_kheap_max_kmalloc_cycles = dt;
    }
    irq_restore(flags);
    return (void*)((uint8_t*)block + sizeof(block_header_t));
}

/*
 * Looks over a part of the heap for writes past the end of a block, each time from where it stopped. The idle task
 * calls it: an overflow is found even if the block is never freed.
 */
static block_header_t* s_patrol;

void kheap_patrol(void) {
    uint64_t flags = irq_save();
    if (!s_patrol) s_patrol = heap_head;
    for (int i = 0; i < 32 && s_patrol; i++) {
        kheap_verify_block(s_patrol);
        s_patrol = s_patrol->next;
    }
    irq_restore(flags);
}

void* kmalloc(size_t size) {
    if (size == 0) return 0;

#if KHEAP_DEBUG
    if (in_interrupt()) {
        kheap_panic("ILLEGAL: kmalloc called from interrupt context / ISR", 0, (uint64_t)size, 0);
    }
#else
    if (in_interrupt()) {
        /* Release behavior: in non-debug/release builds with assertions disabled,
         * kmalloc called from ISR context returns NULL immediately to prevent
         * re-entrancy deadlock or heap corruption. */
        return 0;
    }
#endif

    size = (size + 15) & ~((size_t)15);

    uint64_t t0 = rdtsc_cycles();
    uint64_t flags = irq_save();

    block_header_t* block = bin_find(size);
    if (!block) block = kheap_expand(size);
    if (block) {
        kheap_verify_block(block);
        return kheap_allocate_from_block(block, size, t0, flags);
    }

    /* Truly out of memory */
    uint64_t dt = rdtsc_cycles() - t0;
    if (dt > g_kheap_max_kmalloc_cycles) {
        g_kheap_max_kmalloc_cycles = dt;
    }
    irq_restore(flags);
    return 0;
}

#if CONFIG_KHEAP_TRIM
/* A free block that is exactly a run of whole pages goes back to the frame allocator */
static void kheap_trim(block_header_t* block) {
    uint64_t start = (uint64_t)block;
    uint64_t bytes = sizeof(block_header_t) + block->size + KHEAP_FOOTER_SIZE;
    if ((start | bytes) & (FRAME_SIZE - 1)) return;
    if (block == heap_head) return; /* keep the first chunk: the list never gets empty */
    bin_remove(block);
    if (s_patrol == block) s_patrol = 0;
    block->prev->next = block->next;
    if (block->next) block->next->prev = block->prev;
    else heap_tail = block->prev;
    block->magic = 0;
    pmm_free_contiguous_frames(V2P(start), bytes / FRAME_SIZE);
}
#endif

void kfree(void* ptr) {
    if (!ptr) return;

#if KHEAP_DEBUG
    if (in_interrupt()) {
        kheap_panic("ILLEGAL: kfree called from interrupt context / ISR", ptr, 0, 0);
    }
#else
    if (in_interrupt()) {
        return;
    }
#endif

    uintptr_t v = (uintptr_t) ptr;
    if ((v & 15) != 0 || v < PHYSMAP_BASE) {
        kheap_panic("invalid pointer passed to kfree", ptr, v, 0);
    }

    uint64_t t0 = rdtsc_cycles();
    uint64_t flags = irq_save();

    block_header_t* block = (block_header_t*)((uint8_t*)ptr - sizeof(block_header_t));

    if (block->magic != KHEAP_MAGIC_HEAD) {
        irq_restore(flags);
        kheap_panic("corrupted block header magic (underflow or invalid ptr)", ptr, block->magic, KHEAP_MAGIC_HEAD);
    }

    if (block->free) {
        irq_restore(flags);
        kheap_panic("double free detected", ptr, block->free, 0);
    }

    uint32_t* tail = (uint32_t*)((uint8_t*)block + sizeof(block_header_t) + block->size);
    if (*tail != KHEAP_MAGIC_TAIL) {
        irq_restore(flags);
        kheap_panic("buffer overflow detected on free", ptr, *tail, KHEAP_MAGIC_TAIL);
    }

#if KHEAP_DEBUG
    /* Poison freed payload to immediately surface any use-after-free (B.4) */
    memset(ptr, 0xDD, block->size);
#endif
    *tail = 0;
    block->free = 1;
    block->req_size = 0;

    if (block->next && block->next->free) {
        uint8_t* expected_next = (uint8_t*)block + sizeof(block_header_t) + block->size + KHEAP_FOOTER_SIZE;
        if ((uint8_t*)block->next == expected_next) {
            kheap_verify_block(block->next);
            bin_remove(block->next);
            if (s_patrol == block->next) s_patrol = block;
            block->size += sizeof(block_header_t) + block->next->size + KHEAP_FOOTER_SIZE;
            block->next = block->next->next;
            if (block->next) {
                block->next->prev = block;
            } else {
                heap_tail = block;
            }
        }
    }

    if (block->prev && block->prev->free) {
        uint8_t* expected_prev_end = (uint8_t*)block->prev + sizeof(block_header_t) + block->prev->size + KHEAP_FOOTER_SIZE;
        if (expected_prev_end == (uint8_t*)block) {
            kheap_verify_block(block->prev);
            bin_remove(block->prev);
            if (s_patrol == block) s_patrol = block->prev;
            block->prev->size += sizeof(block_header_t) + block->size + KHEAP_FOOTER_SIZE;
            block->prev->next = block->next;
            if (block->next) {
                block->next->prev = block->prev;
            } else {
                heap_tail = block->prev;
            }
            block = block->prev;
        }
    }
    bin_add(block);

#if CONFIG_KHEAP_TRIM
    kheap_trim(block);
#endif

    uint64_t dt = rdtsc_cycles() - t0;
    if (dt > g_kheap_max_kfree_cycles) {
        g_kheap_max_kfree_cycles = dt;
    }
    irq_restore(flags);
}

#if KHEAP_DEBUG
void kheap_selftest(void) {
    kprintf("[kheap] Running kernel heap hardening self-test...\n");
    serial_printf("[kheap] Running kernel heap hardening self-test...\n");

    #define TEST_BLOCKS 64
    void* ptrs[TEST_BLOCKS];
    size_t sizes[TEST_BLOCKS];

    for (int i = 0; i < TEST_BLOCKS; i++) {
        sizes[i] = ((i % 16) + 1) * 32;
        ptrs[i] = kmalloc(sizes[i]);
        if (!ptrs[i]) {
            kheap_panic("selftest: kmalloc failed", (void*)(uintptr_t)i, sizes[i], 0);
        }
        uint8_t* p = (uint8_t*)ptrs[i];
        for (size_t j = 0; j < sizes[i]; j++) {
            p[j] = (uint8_t)((i * 17 + j) ^ 0x5A);
        }
    }

    for (int i = 0; i < TEST_BLOCKS; i++) {
        uint8_t* p = (uint8_t*)ptrs[i];
        for (size_t j = 0; j < sizes[i]; j++) {
            if (p[j] != (uint8_t)((i * 17 + j) ^ 0x5A)) {
                kheap_panic("selftest: pattern mismatch", ptrs[i], p[j], (i * 17 + j) ^ 0x5A);
            }
        }
    }

    for (int i = 0; i < TEST_BLOCKS; i += 2) {
        kfree(ptrs[i]);
    }

    for (int i = 0; i < TEST_BLOCKS; i += 2) {
        ptrs[i] = kmalloc(sizes[i] + 16);
        if (!ptrs[i]) {
            kheap_panic("selftest: realloc failed", (void*)(uintptr_t)i, sizes[i] + 16, 0);
        }
        uint8_t* p = (uint8_t*)ptrs[i];
        for (size_t j = 0; j < sizes[i] + 16; j++) {
            p[j] = (uint8_t)((i * 19 + j) ^ 0x3C);
        }
    }

    for (int i = 0; i < TEST_BLOCKS; i++) {
        kfree(ptrs[i]);
    }

    /* A full heap: one free block among many must be found without a walk */
    #define FRAG_BLOCKS 1100
    static void* frag_ptrs[FRAG_BLOCKS];
    for (int i = 0; i < FRAG_BLOCKS; i++) {
        frag_ptrs[i] = kmalloc(32);
        if (!frag_ptrs[i]) {
            kheap_panic("selftest: frag kmalloc failed", (void*)(uintptr_t)i, 32, 0);
        }
    }
    /* Free block at index 1050 with many blocks before it */
    void* target_1050 = frag_ptrs[1050];
    kfree(target_1050);
    frag_ptrs[1050] = 0;

    void* probe = kmalloc(32);
    if (!probe) {
        kheap_panic("selftest: probe alloc failed", 0, 32, 0);
    }
    if (probe != target_1050) {
        kheap_panic("selftest: probe did not reuse block 1050", probe, (uint64_t)target_1050, 0);
    }
    if (s_last_steps > 4) {
        kheap_panic("selftest: too many blocks looked at", probe, s_last_steps, 4);
    }
    kfree(probe);

    for (int i = 0; i < FRAG_BLOCKS; i++) {
        if (frag_ptrs[i]) {
            kfree(frag_ptrs[i]);
            frag_ptrs[i] = 0;
        }
    }

    kprintf("[ok] kmalloc finds the free block among 1100 without a walk (%p, %u looked at)\n",
            target_1050, s_last_steps);
    serial_printf("[ok] kmalloc finds the free block among 1100 without a walk (%p, %u looked at)\n",
                  target_1050, s_last_steps);
    kprintf("[ok] Kernel heap self-test passed (canaries, coalescing, dynamic growth)\n");
    serial_printf("[ok] Kernel heap self-test passed (canaries, coalescing, dynamic growth)\n");
}
#endif

int test_kmalloc_walk_bound(void) {
    #define TEST_FRAG_BLOCKS 1100
    static void* frag[TEST_FRAG_BLOCKS];
    for (int i = 0; i < TEST_FRAG_BLOCKS; i++) {
        frag[i] = kmalloc(32);
        if (!frag[i]) return -1;
    }
    void* target = frag[1050];
    kfree(target);
    frag[1050] = 0;

    void* probe = kmalloc(32);
    int ok = 1;
    if (!probe || probe != target || s_last_steps > 4) {
        ok = 0;
    }
    if (probe) kfree(probe);
    for (int i = 0; i < TEST_FRAG_BLOCKS; i++) {
        if (frag[i]) kfree(frag[i]);
    }
    if (ok) {
        kprintf("[ok] test_kmalloc_walk_bound PASSED: probe %p matched block 1050\n", target);
        serial_printf("[ok] test_kmalloc_walk_bound PASSED: probe %p matched block 1050\n", target);
        return 0;
    }
    return -1;
}

int test_kmalloc_isr_context(void) {
    extern volatile int g_irq_nesting;
    process_t* me = scheduler_current();
    if (!me) return -1;

    kprintf("[kheap-test] Testing kmalloc from simulated ISR context (KHEAP_DEBUG=%d)...\n", KHEAP_DEBUG);
    serial_printf("[kheap-test] Testing kmalloc from simulated ISR context (KHEAP_DEBUG=%d)...\n", KHEAP_DEBUG);

    me->in_interrupt = 1;
    g_irq_nesting++;

    /* In debug builds (KHEAP_DEBUG=1), this will panic and halt the kernel */
    void* ptr = kmalloc(64);

    /* In release builds (KHEAP_DEBUG=0), kmalloc returns NULL without panicking */
    g_irq_nesting--;
    me->in_interrupt = 0;

    if (ptr == 0) {
        kprintf("[kheap-test] Release build verified: kmalloc returned NULL from ISR\n");
        serial_printf("[kheap-test] Release build verified: kmalloc returned NULL from ISR\n");
        return 0;
    }
    kfree(ptr);
    return -1;
}

void* memset(void* dest, int c, size_t n) {
    uint8_t* d = (uint8_t*) dest;
    uint8_t val = (uint8_t) c;
    if (n >= 16) {
        while (((uintptr_t)d & 7) && n > 0) { *d++ = val; n--; }
        uint64_t val64 = (uint64_t)val * 0x0101010101010101ULL;
        uint64_t* d64 = (uint64_t*) d;
        size_t q = n >> 3;
        asm volatile ("rep stosq" : "+D"(d64), "+c"(q) : "a"(val64) : "memory");
        d = (uint8_t*) d64;
        n &= 7;
    }
    while (n--) *d++ = val;
    return dest;
}

void* memcpy(void* dest, const void* src, size_t n) {
    uint8_t* d = (uint8_t*) dest;
    const uint8_t* s = (const uint8_t*) src;
    if (n >= 16) {
        size_t q = n >> 3;
        asm volatile ("rep movsq" : "+D"(d), "+S"(s), "+c"(q) : : "memory");
        n &= 7;
    }
    while (n--) *d++ = *s++;
    return dest;
}

void* memmove(void* dest, const void* src, size_t n) {
    uint8_t* d = (uint8_t*) dest;
    const uint8_t* s = (const uint8_t*) src;
    if (d == s || n == 0) return dest;
    if (d < s || d >= s + n) {
        return memcpy(dest, src, n);
    }
    d += n;
    s += n;
    while (n >= 8) {
        d -= 8;
        s -= 8;
        *(uint64_t*)d = *(const uint64_t*)s;
        n -= 8;
    }
    while (n--) {
        *(--d) = *(--s);
    }
    return dest;
}

char* strcpy(char* dest, const char* src) {
    char* d = dest;
    while ((*d++ = *src++));
    return dest;
}

char* strncpy(char* dest, const char* src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i] != '\0'; i++) dest[i] = src[i];
    for (; i < n; i++) dest[i] = '\0';
    return dest;
}
