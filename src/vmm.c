#include "vmm.h"
#include "pmm.h"
#include "paging.h"
#include "serial.h"
#include "vma.h"
#include "io.h"

/* 4-Level Paging Helpers on x86-64:
   Virtual Address 48-bit canonical:
     PML4 index: (vaddr >> 39) & 0x1FF  (512 entries)
     PDPT index: (vaddr >> 30) & 0x1FF  (512 entries)
     PD index:   (vaddr >> 21) & 0x1FF  (512 entries)
     PT index:   (vaddr >> 12) & 0x1FF  (512 entries)
*/

static uint64_t alloc_page_table(int agent_id, const char* detail) {
#ifdef MYOS_MUTATE_MEM_TABLES
    agent_id = 0;
#endif
    return pmm_alloc_agent_frame(agent_id, detail);
}

address_space_t vmm_create_address_space(int agent_id) {
    address_space_t as = {.agent_id = agent_id};

    uint64_t pml4_phys = alloc_page_table(agent_id, "memory: page-table root");
    if (!pml4_phys) {
        serial_printf("[vmm] out of physical memory for PML4 table\n");
        return as;
    }

    uint64_t* pml4 = (uint64_t*) P2V(pml4_phys);
    for (int i = 0; i < 512; i++) pml4[i] = 0;

    /* Copy kernel higher-half mappings (entries 256..511) from master boot_pml4:
       PML4[256]: Direct Physical Map (0xFFFF800000000000)
       PML4[511]: Kernel Code/Data image (-2GB: 0xFFFFFFFF80000000)
    */
    uint64_t* master_pml4 = paging_get_kernel_pml4_virt();
    for (int i = 256; i < 512; i++) {
        pml4[i] = master_pml4[i];
    }

    as.pml4 = pml4;
    as.pml4_phys = pml4_phys;
    return as;
}

int vmm_map_page(address_space_t* as, uint64_t vaddr, uint64_t frame_phys, uint64_t pte_flags) {
    if (!as || !as->pml4) return -1;

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FFULL;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FFULL;

    /* Disallow user space mappings above canonical lower half */
    if (pml4_idx >= 256) return -1;

    uint64_t flags = irq_save();
    uint64_t indices[] = {pml4_idx, pdpt_idx, pd_idx};
    uint64_t* table = as->pml4;
    uint64_t* added[3];
    size_t added_count = 0;
    for (size_t level = 0; level < 3; ++level) {
        uint64_t* entry = &table[indices[level]];
        if (!(*entry & PAGE_PRESENT)) {
            uint64_t frame = alloc_page_table(as->agent_id, "memory: page-table level");
            if (!frame) {
                while (added_count) {
                    uint64_t* partial = added[--added_count];
                    pmm_unref(*partial & ~0xFFFULL);
                    *partial = 0;
                }
                irq_restore(flags);
                return -1;
            }
            uint64_t* next = (uint64_t*)P2V(frame);
            for (size_t i = 0; i < 512; ++i) next[i] = 0;
            *entry = frame | PAGE_PRESENT | PAGE_WRITE | PAGE_USER;
            added[added_count++] = entry;
        }
        table = (uint64_t*)P2V(*entry & ~0xFFFULL);
    }
    table[pt_idx] = (frame_phys & ~0xFFFULL) | pte_flags;
    irq_restore(flags);
    return 0;
}

uint64_t vmm_map_user_page(address_space_t* as, uint64_t vaddr) {
    uint64_t frame_phys = pmm_alloc_agent_frame(as->agent_id, "memory: initial user page");
    if (!frame_phys) return 0;
    if (vmm_map_page(as, vaddr, frame_phys, PAGE_PRESENT | PAGE_WRITE | PAGE_USER | PAGE_NX) != 0) {
        pmm_unref(frame_phys);
        return 0;
    }
    return frame_phys;
}

void vmm_unmap_user_page(address_space_t* as, uint64_t vaddr) {
    if (!as || !as->pml4) return;

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FFULL;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FFULL;

    if (pml4_idx >= 256) return;

    if (!(as->pml4[pml4_idx] & PAGE_PRESENT)) return;
    uint64_t* pdpt = (uint64_t*) P2V(as->pml4[pml4_idx] & ~0xFFFULL);

    if (!(pdpt[pdpt_idx] & PAGE_PRESENT)) return;
    uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);

    if (!(pd[pd_idx] & PAGE_PRESENT)) return;
    uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);

    if (pt[pt_idx] & PAGE_PRESENT) {
        uint64_t frame_phys = pt[pt_idx] & ~0xFFFULL & ~(1ULL << 63);
        pt[pt_idx] = 0;
        if (pmm_is_ram(frame_phys)) {
            pmm_unref(frame_phys);
        }
        invlpg_page(vaddr);
    }
}

void vmm_write_protect(address_space_t* as, uint64_t vaddr, uint64_t frame_phys) {
    if (!as || !as->pml4 || vaddr >= 0x0000800000000000ULL) return;
    const uint64_t flags = irq_save();
    uint64_t* table = as->pml4;
    for (int shift = 39; shift > 12 && table; shift -= 9) {
        const uint64_t e = table[(vaddr >> shift) & 0x1FF];
        table = e & PAGE_PRESENT ? P2V(e & ~0xFFFULL & ~(1ULL << 63)) : 0;
    }
    if (table) {
        uint64_t* pte = &table[(vaddr >> 12) & 0x1FF];
        if ((*pte & PAGE_PRESENT) && (*pte & ~0xFFFULL & ~(1ULL << 63)) == frame_phys) {
            *pte &= ~(uint64_t)PAGE_WRITE;
            invlpg_page(vaddr);
        }
    }
    irq_restore(flags);
}

void vmm_destroy_address_space(address_space_t* as) {
    if (!as || !as->pml4) return;

    for (uint64_t pml4_idx = 0; pml4_idx < 256; pml4_idx++) {
        if (!(as->pml4[pml4_idx] & PAGE_PRESENT)) continue;
        uint64_t pdpt_phys = as->pml4[pml4_idx] & ~0xFFFULL;
        uint64_t* pdpt = (uint64_t*) P2V(pdpt_phys);

        for (uint64_t pdpt_idx = 0; pdpt_idx < 512; pdpt_idx++) {
            if (!(pdpt[pdpt_idx] & PAGE_PRESENT)) continue;
            uint64_t pd_phys = pdpt[pdpt_idx] & ~0xFFFULL;
            uint64_t* pd = (uint64_t*) P2V(pd_phys);

            for (uint64_t pd_idx = 0; pd_idx < 512; pd_idx++) {
                if (!(pd[pd_idx] & PAGE_PRESENT)) continue;
                uint64_t pt_phys = pd[pd_idx] & ~0xFFFULL;
                uint64_t* pt = (uint64_t*) P2V(pt_phys);

                for (uint64_t pt_idx = 0; pt_idx < 512; pt_idx++) {
                    if (pt[pt_idx] & PAGE_PRESENT) {
                        uint64_t frame_phys = pt[pt_idx] & ~0xFFFULL & ~(1ULL << 63);
                        if (pmm_is_ram(frame_phys)) {
                            pmm_unref(frame_phys);
                        }
                    }
                }
                pmm_unref(pt_phys);
            }
            pmm_unref(pd_phys);
        }
        pmm_unref(pdpt_phys);
    }

    pmm_unref(as->pml4_phys);
    as->pml4 = 0;
    as->pml4_phys = 0;
}

int vmm_clone_user_pages(address_space_t* dst, address_space_t* src, struct process* owner) {
    uint64_t vf = irq_save();
    for (uint64_t pml4_idx = 0; pml4_idx < 256; pml4_idx++) {
        if (!(src->pml4[pml4_idx] & PAGE_PRESENT)) continue;
        uint64_t* pdpt = (uint64_t*) P2V(src->pml4[pml4_idx] & ~0xFFFULL);

        for (uint64_t pdpt_idx = 0; pdpt_idx < 512; pdpt_idx++) {
            if (!(pdpt[pdpt_idx] & PAGE_PRESENT)) continue;
            uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);

            for (uint64_t pd_idx = 0; pd_idx < 512; pd_idx++) {
                if (!(pd[pd_idx] & PAGE_PRESENT)) continue;
                uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);

                for (uint64_t pt_idx = 0; pt_idx < 512; pt_idx++) {
                    uint64_t pte = pt[pt_idx];
                    if (!(pte & PAGE_PRESENT)) continue;

                    uint64_t frame_phys = pte & ~0xFFFULL & ~(1ULL << 63);
                    uint64_t flags = pte & 0xFFFULL;
                    uint64_t nx = pte & (1ULL << 63);

                    uint64_t vaddr = (pml4_idx << 39) | (pdpt_idx << 30) | (pd_idx << 21) | (pt_idx << 12);

                    if (pmm_is_ram(frame_phys)) {
                        vma_t* v = vma_head(owner); /* interrupts are off */
                        while (v) {
                            if (v->start <= vaddr && vaddr < v->end) break;
                            v = v->next;
                        }
                        int is_shared = (v && (v->flags & VMA_FLAG_SHARED));

                        if (is_shared) {
                            if (vma_maps_cache(v)) flags &= ~(uint64_t)PAGE_WRITE; /* it asks when it writes */
                            if (vmm_map_page(dst, vaddr, frame_phys, flags | nx) != 0) {
                                paging_flush(src->pml4_phys);
                                irq_restore(vf);
                                return -1;
                            }
                            pmm_ref(frame_phys);
                        } else {
                            if (flags & PAGE_WRITE) {
                                flags &= ~PAGE_WRITE;
                                flags |= PTE_COW;
                            }
                            if (vmm_map_page(dst, vaddr, frame_phys, flags | nx) != 0) {
                                paging_flush(src->pml4_phys);
                                irq_restore(vf);
                                return -1;
                            }
                            /* Increment refcount BEFORE marking src PTE_COW so a sibling thread
                               cannot observe PTE_COW with refcount == 1 */
                            pmm_ref(frame_phys);
                            if (flags & PTE_COW) {
                                pt[pt_idx] = frame_phys | flags | nx;
                            }
                        }
                    } else {
                        if (vmm_map_page(dst, vaddr, frame_phys, flags | nx) != 0) {
                            paging_flush(src->pml4_phys);
                            irq_restore(vf);
                            return -1;
                        }
                    }
                }
            }
        }
    }

    paging_flush(src->pml4_phys);
    irq_restore(vf);
    return 0;
}

uint64_t vmm_resident_pages(address_space_t* as) {
    uint64_t quarters = 0; /* a private page counts 4, one shared by two 2, by more 0 or 1 */
    if (!as->pml4) return 0;
    for (int a = 0; a < 256; a++) {
        if (!(as->pml4[a] & PAGE_PRESENT)) continue;
        uint64_t* pdpt = (uint64_t*) P2V(as->pml4[a] & ~0xFFFULL);
        for (int b = 0; b < 512; b++) {
            if (!(pdpt[b] & PAGE_PRESENT)) continue;
            uint64_t* pd = (uint64_t*) P2V(pdpt[b] & ~0xFFFULL);
            for (int c = 0; c < 512; c++) {
                if (!(pd[c] & PAGE_PRESENT)) continue;
                uint64_t* pt = (uint64_t*) P2V(pd[c] & ~0xFFFULL);
                for (int d = 0; d < 512; d++) {
                    if (!(pt[d] & PAGE_PRESENT)) continue;
                    uint16_t users = pmm_refcount(pt[d] & ~0xFFFULL & ~(1ULL << 63));
                    if (users) quarters += 4 / users;
                }
            }
        }
    }
    return quarters / 4;
}

uint64_t vmm_virt_to_phys(address_space_t* as, uint64_t vaddr) {
    if (!as || !as->pml4) return 0;

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FFULL;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FFULL;

    if (pml4_idx >= 256) return 0;

    if (!(as->pml4[pml4_idx] & PAGE_PRESENT)) return 0;
    uint64_t* pdpt = (uint64_t*) P2V(as->pml4[pml4_idx] & ~0xFFFULL);

    if (!(pdpt[pdpt_idx] & PAGE_PRESENT)) return 0;
    uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);

    if (!(pd[pd_idx] & PAGE_PRESENT)) return 0;
    uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);

    if (!(pt[pt_idx] & PAGE_PRESENT)) return 0;
    uint64_t frame_phys = pt[pt_idx] & ~0xFFFULL & ~(1ULL << 63);
    return frame_phys | (vaddr & 0xFFFULL);
}

void vmm_switch(address_space_t* as) {
    asm volatile ("mov %0, %%cr3" : : "r"(as->pml4_phys) : "memory");
}

void vmm_switch_to_kernel(void) {
    asm volatile ("mov %0, %%cr3" : : "r"(paging_get_kernel_pml4_phys()) : "memory");
}
