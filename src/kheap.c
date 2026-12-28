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

static block_header_t* kheap_expand(size_t size, block_header_t* last) {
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
            last->size += sizeof(block_header_t) + new_block->size + KHEAP_FOOTER_SIZE;
            last->next = 0;
            return last;
        }
    } else {
        heap_head = new_block;
    }

    return new_block;
}

void kheap_init(void) {
    heap_head = 0;
    /* Pre-allocate initial heap sized to RAM (2MB on >=128MB, 1MB on 64MB) so bcache + daemon sockets + execve pool don't trigger mid-test chunk expansion */
    size_t init_chunks = CONFIG_KHEAP_INITIAL;
    kheap_expand(init_chunks * KHEAP_CHUNK_MIN, 0);
    terminal_writestring("[ok] Kernel heap initialized (dynamic, direct-map)\n");

#if KHEAP_DEBUG
    kheap_selftest();
#endif
}

static void* kheap_allocate_from_block(block_header_t* block, size_t size, uint64_t t0, uint64_t flags) {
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
        }
        block->next = remainder;
        block->size = size;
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

static uint32_t s_kheap_fallback_allocs = 0;

uint32_t kheap_get_fallback_allocs(void) {
    return s_kheap_fallback_allocs;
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

    block_header_t* block = heap_head;
    block_header_t* last = 0;
    int walk_count = 0;

    while (block) {
        if (++walk_count > 1024) {
            /* Bound the initial free-list walk to avoid long interrupt blackout */
            break;
        }
        kheap_verify_block(block);
        if (block->free && block->size >= size) {
            return kheap_allocate_from_block(block, size, t0, flags);
        }
        last = block;
        block = block->next;
    }

    /* Fallback path: bound reached without finding a fit in initial 1024 entries.
     * Resume searching remainder of free list beyond 1024 entries so that a fit
     * under heavy fragmentation succeeds via the fallback path without needlessly
     * expanding the heap. */
    while (block) {
        kheap_verify_block(block);
        if (block->free && block->size >= size) {
            s_kheap_fallback_allocs++;
            return kheap_allocate_from_block(block, size, t0, flags);
        }
        last = block;
        block = block->next;
    }

    /* Free list fully exhausted, now expand the heap from tail */
    block_header_t* tail = last ? last : heap_head;
    while (tail && tail->next) {
        tail = tail->next;
    }

    block_header_t* expanded = kheap_expand(size, tail);
    if (expanded) {
        return kheap_allocate_from_block(expanded, size, t0, flags);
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
    block->prev->next = block->next;
    if (block->next) block->next->prev = block->prev;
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
            block->size += sizeof(block_header_t) + block->next->size + KHEAP_FOOTER_SIZE;
            block->next = block->next->next;
            if (block->next) {
                block->next->prev = block;
            }
        }
    }

    if (block->prev && block->prev->free) {
        uint8_t* expected_prev_end = (uint8_t*)block->prev + sizeof(block_header_t) + block->prev->size + KHEAP_FOOTER_SIZE;
        if (expected_prev_end == (uint8_t*)block) {
            kheap_verify_block(block->prev);
            block->prev->size += sizeof(block_header_t) + block->size + KHEAP_FOOTER_SIZE;
            block->prev->next = block->next;
            if (block->next) {
                block->next->prev = block->prev;
            }
            block = block->prev;
        }
    }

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

    /* Fragmentation and 1024-walk-bound fallback test */
    #define FRAG_BLOCKS 1100
    static void* frag_ptrs[FRAG_BLOCKS];
    for (int i = 0; i < FRAG_BLOCKS; i++) {
        frag_ptrs[i] = kmalloc(32);
        if (!frag_ptrs[i]) {
            kheap_panic("selftest: frag kmalloc failed", (void*)(uintptr_t)i, 32, 0);
        }
    }
    /* Free block at index 1050 (strictly beyond the 1024 fast-walk bound) */
    void* target_1050 = frag_ptrs[1050];
    kfree(target_1050);
    frag_ptrs[1050] = 0;

    uint32_t fb_before = s_kheap_fallback_allocs;
    /* Allocate 32 bytes: fast path (1024 blocks) won't find a free block.
     * Fallback path MUST find block 1050 beyond entry 1024 and succeed. */
    void* probe = kmalloc(32);
    if (!probe) {
        kheap_panic("selftest: probe alloc beyond 1024 bound failed", 0, 32, 0);
    }
    if (probe != target_1050) {
        kheap_panic("selftest: probe did not reuse block 1050 via fallback path", probe, (uint64_t)target_1050, 0);
    }
    if (s_kheap_fallback_allocs <= fb_before) {
        kheap_panic("selftest: fallback path count was not incremented", (void*)(uintptr_t)s_kheap_fallback_allocs, fb_before, 0);
    }
    kfree(probe);

    for (int i = 0; i < FRAG_BLOCKS; i++) {
        if (frag_ptrs[i]) {
            kfree(frag_ptrs[i]);
            frag_ptrs[i] = 0;
        }
    }

    kprintf("[ok] kmalloc 1024-walk-bound fallback verified (block 1050 reused at %p, fallback_allocs=%u)\n",
            target_1050, s_kheap_fallback_allocs);
    serial_printf("[ok] kmalloc 1024-walk-bound fallback verified (block 1050 reused at %p, fallback_allocs=%u)\n",
                  target_1050, s_kheap_fallback_allocs);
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

    uint32_t fb_before = s_kheap_fallback_allocs;
    void* probe = kmalloc(32);
    int ok = 1;
    if (!probe || probe != target || s_kheap_fallback_allocs <= fb_before) {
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
