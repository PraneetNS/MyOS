#include "kstack.h"
#include "io.h"
#include "paging.h"
#include "pmm.h"
#include "process.h"
#include "scheduler.h"
#include "serial.h"
#include "string.h"

static uint64_t* get_or_alloc_table(uint64_t* entry) {
    if (!(*entry & PAGE_PRESENT)) {
        uint64_t frame = pmm_alloc_frame();
        if (!frame) return NULL;
        uint64_t* p = (uint64_t*) P2V(frame);
        for (int i = 0; i < 512; i++) p[i] = 0;
        *entry = frame | PAGE_PRESENT | PAGE_WRITE;
    }
    return (uint64_t*) P2V(*entry & ~0xFFFULL);
}

void kstack_init(void) {
    /* Virtual region 0xFFFFFFFFB0000000..0xFFFFFFFFB8000000 is reserved for kstack.
     * Pre-allocate the master page tables (PDPT, PD, PTs) for all MAX_PROCESSES slots
     * so that process creation never lazily allocates page table frames.
     */
    uint64_t* master_pml4 = paging_get_kernel_pml4_virt();
    uint64_t total_size = (uint64_t)MAX_PROCESSES * KSTACK_SLOT_SIZE;
    for (uint64_t va = KSTACK_AREA_BASE; va < KSTACK_AREA_BASE + total_size; va += 0x200000ULL) {
        uint64_t pml4_idx = (va >> 39) & 0x1FFULL;
        uint64_t pdpt_idx = (va >> 30) & 0x1FFULL;
        uint64_t pd_idx   = (va >> 21) & 0x1FFULL;
        uint64_t* pdpt = get_or_alloc_table(&master_pml4[pml4_idx]);
        if (pdpt) {
            uint64_t* pd = get_or_alloc_table(&pdpt[pdpt_idx]);
            if (pd) {
                get_or_alloc_table(&pd[pd_idx]);
            }
        }
    }
    serial_printf("[kstack] Initialized kernel stack allocator with guard pages (area: 0x%016llx)\n",
                  (unsigned long long)KSTACK_AREA_BASE);
}

int kstack_alloc(int slot, int agent_id, uint8_t** out_base, uint64_t* out_top) {
    if (slot < 0 || slot >= MAX_PROCESSES) return -1;
#ifdef MYOS_MUTATE_MEM_KSTACK
    agent_id = 0;
#endif

    uint64_t slot_base = KSTACK_AREA_BASE + (uint64_t)slot * KSTACK_SLOT_SIZE;
    uint64_t stack_base = slot_base + KSTACK_GUARD_SIZE;
    uint64_t num_pages = PROC_KERNEL_STACK_SIZE / 4096ULL;
    uint64_t* master_pml4 = paging_get_kernel_pml4_virt();

    /* 1. Ensure the guard page is unmapped */
    uint64_t pml4_idx = (slot_base >> 39) & 0x1FFULL;
    uint64_t pdpt_idx = (slot_base >> 30) & 0x1FFULL;
    uint64_t pd_idx   = (slot_base >> 21) & 0x1FFULL;
    uint64_t pt_idx   = (slot_base >> 12) & 0x1FFULL;

    uint64_t* pdpt = get_or_alloc_table(&master_pml4[pml4_idx]);
    if (!pdpt) return -1;
    uint64_t* pd = get_or_alloc_table(&pdpt[pdpt_idx]);
    if (!pd) return -1;
    uint64_t* pt = get_or_alloc_table(&pd[pd_idx]);
    if (!pt) return -1;

    pt[pt_idx] = 0; /* Guard page: unmapped */
    invlpg_page(slot_base);

    /* 2. Allocate and map stack pages */
    for (uint64_t i = 0; i < num_pages; i++) {
        uint64_t page_va = stack_base + i * 4096ULL;
        uint64_t p_idx = (page_va >> 39) & 0x1FFULL;
        uint64_t d_idx = (page_va >> 30) & 0x1FFULL;
        uint64_t c_idx = (page_va >> 21) & 0x1FFULL;
        uint64_t t_idx = (page_va >> 12) & 0x1FFULL;

        uint64_t* p_pdpt = get_or_alloc_table(&master_pml4[p_idx]);
        if (!p_pdpt) return -1;
        uint64_t* p_pd = get_or_alloc_table(&p_pdpt[d_idx]);
        if (!p_pd) return -1;
        uint64_t* p_pt = get_or_alloc_table(&p_pd[c_idx]);
        if (!p_pt) return -1;

        uint64_t frame = pmm_alloc_agent_frame(agent_id, "memory: kernel stack");
        if (!frame) {
            kstack_free(slot);
            return -1;
        }

        p_pt[t_idx] = frame | PAGE_PRESENT | PAGE_WRITE | PAGE_NX;
        invlpg_page(page_va);
    }

    /* 3. Paint stack with signature byte for high-water mark tracking */
    uint8_t* base_ptr = (uint8_t*)stack_base;
    for (size_t i = 0; i < PROC_KERNEL_STACK_SIZE; i++) {
        base_ptr[i] = KSTACK_PAINT_BYTE;
    }

    *out_base = base_ptr;
    *out_top  = stack_base + PROC_KERNEL_STACK_SIZE;
    return 0;
}

void kstack_free(int slot) {
    if (slot < 0 || slot >= MAX_PROCESSES) return;

    uint64_t slot_base = KSTACK_AREA_BASE + (uint64_t)slot * KSTACK_SLOT_SIZE;
    uint64_t stack_base = slot_base + KSTACK_GUARD_SIZE;
    uint64_t num_pages = PROC_KERNEL_STACK_SIZE / 4096ULL;
    uint64_t* master_pml4 = paging_get_kernel_pml4_virt();

    for (uint64_t i = 0; i < num_pages; i++) {
        uint64_t page_va = stack_base + i * 4096ULL;
        uint64_t p_idx = (page_va >> 39) & 0x1FFULL;
        uint64_t d_idx = (page_va >> 30) & 0x1FFULL;
        uint64_t c_idx = (page_va >> 21) & 0x1FFULL;
        uint64_t t_idx = (page_va >> 12) & 0x1FFULL;

        if (!(master_pml4[p_idx] & PAGE_PRESENT)) continue;
        uint64_t* pdpt = (uint64_t*) P2V(master_pml4[p_idx] & ~0xFFFULL);
        if (!(pdpt[d_idx] & PAGE_PRESENT)) continue;
        uint64_t* pd = (uint64_t*) P2V(pdpt[d_idx] & ~0xFFFULL);
        if (!(pd[c_idx] & PAGE_PRESENT)) continue;
        uint64_t* pt = (uint64_t*) P2V(pd[c_idx] & ~0xFFFULL);

        if (pt[t_idx] & PAGE_PRESENT) {
            uint64_t frame = pt[t_idx] & ~0xFFFULL & ~(1ULL << 63);
            if (frame) {
                pmm_free_frame(frame);
            }
            pt[t_idx] = 0;
            invlpg_page(page_va);
        }
    }
}

size_t kstack_get_hwm(process_t* p) {
    if (!p) return 0;
    uint8_t* ptr = p->kernel_stack_base;
    size_t unused = 0;
    /* The process can end while we look, which frees its stack. So look at one page at a time without interrupts. */
    for (size_t end = 4096; ptr && end <= PROC_KERNEL_STACK_SIZE && unused == end - 4096; end += 4096) {
        uint64_t f = irq_save();
#ifndef MYOS_MUTATE_PROC_RACE
        if (p->kernel_stack_base != ptr) {
            irq_restore(f);
            return 0;
        }
#endif
        while (unused < end && ptr[unused] == KSTACK_PAINT_BYTE) unused++;
        irq_restore(f);
#if defined(MYOS_STRESS) || defined(MYOS_MUTATE_PROC_RACE)
        if (p != scheduler_current()) scheduler_yield(); /* what the timer does here once in a while */
#endif
    }
    if (!ptr) return 0;
    return PROC_KERNEL_STACK_SIZE - unused;
}

int is_kstack_guard_fault(uint64_t fault_addr, process_t* p) {
    if (!p || !p->kernel_stack_base) return 0;
    uint64_t guard_start = (uint64_t)p->kernel_stack_base - KSTACK_GUARD_SIZE;
    uint64_t guard_end   = (uint64_t)p->kernel_stack_base;
    return (fault_addr >= guard_start && fault_addr < guard_end);
}

__attribute__((noinline, optimize("O0"))) void trigger_stack_overflow(volatile int d) {
    volatile char buf[2048];
    buf[0] = (char)d;
    trigger_stack_overflow(d + 1);
    buf[1] = (char)d;
}

/* For the log when a stack was too small: what is on it that looks like a return address */
void kstack_report(const struct process* p, uint64_t rsp) {
    extern char kernel_text_end[];
    const uint64_t base = (uint64_t)p->kernel_stack_base;
    serial_printf("[kstack] rsp=%lx stack %lx to %lx, return addresses:", (unsigned long)rsp, (unsigned long)base, (unsigned long)p->kernel_stack_top);
    int n = 0;
    for (uint64_t at = base; at < p->kernel_stack_top && n < 48; at += 8) {
        const uint64_t v = *(const uint64_t*)at;
        if (v >= 0xFFFFFFFF80100000ULL && v < (uint64_t)kernel_text_end) {
            serial_printf(" %lx", (unsigned long)v);
            n++;
        }
    }
    serial_printf("\n");
}
