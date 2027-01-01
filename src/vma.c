#include "vma.h"
#include "kheap.h"
#include "vfs.h"
#include "process.h"
#include "vmm.h"
#include "pmm.h"
#include "io.h"
#include "paging.h"
#include "errno.h"
#include "agent.h"

void vma_set_file_path(vma_t* vma, const char* path) {
    if (!vma) return;
    if (!path) {
        vma->file_path[0] = '\0';
        return;
    }
    int i = 0;
    while (path[i] && i < 255) {
        vma->file_path[i] = path[i];
        i++;
    }
    vma->file_path[i] = '\0';
}

vma_t* vma_create(uint64_t start, uint64_t end, uint32_t prot, uint32_t flags,
                  struct vnode* file, uint64_t offset, uint64_t file_size) {
    vma_t* vma = (vma_t*) kmalloc(sizeof(vma_t));
    if (!vma) return NULL;

    vma->start = start;
    vma->end = end;
    vma->prot = prot;
    vma->flags = flags;
    vma->file = file;
    vma->offset = offset;
    vma->file_size = file_size;
    vma->file_id = 0;
    vma->file_path[0] = '\0';
    vma->next = NULL;

    if (vma->file) {
        vnode_ref(vma->file);
    }

    return vma;
}

int vma_insert(vma_t** list_head, vma_t* vma) {
    if (!list_head || !vma) return -1;

    vma_t* prev = NULL;
    vma_t* curr = *list_head;

    while (curr && curr->start < vma->start) {
        prev = curr;
        curr = curr->next;
    }

    if (prev && prev->end > vma->start) {
        return -1;
    }

    if (curr && vma->end > curr->start) {
        return -1;
    }

    if (!prev) {
        vma->next = *list_head;
        *list_head = vma;
    } else {
        vma->next = prev->next;
        prev->next = vma;
    }

    return 0;
}

/*
 * The threads of a program share one list, and any of them can be interrupted at any moment for another one. So:
 *  - the list begins at group->vma_list. The copy in each thread may be out of date; vma_head() corrects it.
 *  - the list is walked and changed only with interrupts off, and a pointer into it is good only for as long.
 *    Whoever needs an area for longer takes a copy with vma_get().
 */
vma_t* vma_head(process_t* proc) {
#ifndef MYOS_MUTATE_VMA_HEAD
    if (proc->group && proc->group->vma_list) proc->vma_list = proc->group->vma_list;
#endif
    return proc->vma_list;
}

static void set_head(process_t* proc, vma_t* head) {
    proc->vma_list = head;
    if (proc->group) proc->group->vma_list = head;
}

vma_t* vma_find(process_t* proc, uint64_t addr) {
    if (!proc) return NULL;
    vma_t* curr = vma_head(proc);
    while (curr) {
        if (curr->start <= addr && addr < curr->end) {
            return curr;
        }
        curr = curr->next;
    }
    return NULL;
}

int vma_get(process_t* proc, uint64_t addr, vma_t* copy) {
    const uint64_t flags = irq_save();
    const vma_t* vma = vma_find(proc, addr);
    if (vma) {
        memcpy(copy, vma, __builtin_offsetof(vma_t, file_path));
        copy->file_path[0] = '\0';
        copy->next = NULL;
        if (copy->file) vnode_ref(copy->file);
    }
    irq_restore(flags);
    return vma != NULL;
}

int vma_rights(process_t* proc, uint64_t addr, uint32_t* prot, uint64_t* end) {
    const uint64_t flags = irq_save();
    const vma_t* vma = vma_find(proc, addr);
    if (vma) {
        *prot = vma->prot;
        *end = vma->end;
    }
    irq_restore(flags);
    return vma != NULL;
}

void vma_grow_stack(process_t* proc, uint64_t addr) {
    const uint64_t flags = irq_save();
    for (vma_t* v = vma_head(proc); v; v = v->next) {
        if (!(v->flags & VMA_FLAG_STACK)) continue;
        if (addr < v->start) v->start = addr & ~0xFFFULL;
        break;
    }
    irq_restore(flags);
}

void vma_set_heap_end(process_t* proc, uint64_t end) {
    const uint64_t flags = irq_save();
    for (vma_t* v = vma_head(proc); v; v = v->next) {
        if (!(v->flags & VMA_FLAG_HEAP)) continue;
        v->end = end;
        break;
    }
    irq_restore(flags);
}

/* A copy of the whole list of a process, for a new one */
vma_t* vma_clone_of(process_t* proc) {
    const uint64_t flags = irq_save();
    vma_t* copy = vma_clone_list(vma_head(proc));
    irq_restore(flags);
    return copy;
}

vma_t* vma_clone_list(vma_t* head) {
    vma_t* new_head = NULL;
    vma_t** tail = &new_head;

    while (head) {
        vma_t* clone = vma_create(head->start, head->end, head->prot, head->flags,
                                  head->file, head->offset, head->file_size);
        if (!clone) {
            vma_free_list(new_head);
            return NULL;
        }
        vma_set_file_path(clone, head->file_path);
        clone->file_id = head->file_id;
        *tail = clone;
        tail = &clone->next;
        head = head->next;
    }

    return new_head;
}

void vma_free_list(vma_t* head) {
    while (head) {
        vma_t* next = head->next;
        if (head->file) {
            vnode_unref(head->file);
        }
        kfree(head);
        head = next;
    }
}

#if CONFIG_SHARE_FILE_PAGES
/* Inode in the high half, so that vma_file_changed() finds it; size and time in the low half */
void vma_identify_file(vma_t* vma) {
    struct stat st;
    if (!vma->file || !vma->file->ops || !vma->file->ops->stat || vma->file->ops->stat(vma->file, &st) != 0) return;
    vma->file_id = ((uint64_t)st.st_ino << 32) | ((st.st_size * 2654435761U) ^ st.st_mtime);
}

/* Can the pages of this process be looked at from outside, with interrupts off? A process that is
   ending has its list freed, one that is being killed may have scratch pages mapped (paging.c). */
static int vmas_are_stable(process_t* p) {
    return (p->state == PROC_READY || p->state == PROC_WAITING) && !p->exiting && p->as.pml4 && !p->is_kernel_task &&
           p->group && !p->group->was_threaded && !(p->sig_pending & sigmask(SIGKILL));
}

int vma_share_file_page(process_t* proc, const vma_t* vma, uint64_t page_va) {
    if (!vma->file_id || (vma->prot & VMA_PROT_WRITE)) return -1;
    uint64_t off = page_va - vma->start;
    int rc = -1;
    uint64_t flags = irq_save();
    const vma_t* mine = vma_find(proc, page_va);
    if (!mine || mine->file_id != vma->file_id) { /* vma is a copy, and this has changed since */
        irq_restore(flags);
        return -1;
    }
    for (int i = 1; i < MAX_PROCESSES && rc != 0; i++) {
        process_t* other = process_table_entry(i);
        if (other == proc || !vmas_are_stable(other)) continue;
        for (vma_t* v = other->vma_list; v; v = v->next) {
            /* The same segment of the same program, never written by the other process */
            if (v->file_id != vma->file_id || v->file->ops != vma->file->ops || (v->prot & VMA_PROT_WRITE) ||
                v->offset != vma->offset || v->file_size != vma->file_size || off >= v->end - v->start) continue;
            uint64_t frame = vmm_virt_to_phys(&other->as, v->start + off);
            /* An agent's pages count against its budget, so others do not live off them */
            int owner = frame ? pmm_frame_agent_id(frame) : 0;
            if (!frame || (owner != 0 && owner != proc->agent_id)) continue;
            uint64_t pte = PAGE_PRESENT | PAGE_USER | ((vma->prot & VMA_PROT_EXEC) ? 0 : PAGE_NX);
            if (vmm_virt_to_phys(&proc->as, page_va) == 0) {
                pmm_ref(frame);
                if (vmm_map_page(&proc->as, page_va, frame, pte) != 0) {
                    pmm_unref(frame);
                    break;
                }
            }
            rc = 0;
            break;
        }
    }
    irq_restore(flags);
    return rc;
}

/* A file is written: whoever starts it from now on must not get pages of the old contents */
void vma_file_changed(uint32_t inode) {
    uint64_t flags = irq_save();
    for (int i = 1; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (!vmas_are_stable(p)) continue; /* never a source of pages either */
        for (vma_t* v = p->vma_list; v; v = v->next)
            if ((uint32_t)(v->file_id >> 32) == inode) v->file_id = 0;
    }
    irq_restore(flags);
}
#endif

int vma_overlaps(process_t* proc, uint64_t start, uint64_t end) {
    if (!proc) return 0;
    vma_t* curr = vma_head(proc);
    while (curr) {
        if (!(end <= curr->start || start >= curr->end)) {
            return 1;
        }
        curr = curr->next;
    }
    return 0;
}

#define MMAP_BOTTOM_LIMIT 0x0000700000000000ULL
#define MMAP_TOP_START    0x00007F0000000000ULL

uint64_t vma_find_free_gap(process_t* proc, uint64_t len) {
    return proc ? vma_find_free_gap_in(vma_head(proc), proc->aslr_mmap_offset, len) : 0;
}

uint64_t vma_find_free_gap_in(vma_t* list, uint64_t aslr_offset, uint64_t len) {
    if (len == 0) return 0;
    len = (len + 4095) & ~4095ULL;

    uint64_t mmap_top = MMAP_TOP_START;
    if (aslr_offset > 0 && aslr_offset < (MMAP_TOP_START - MMAP_BOTTOM_LIMIT - len)) {
        mmap_top -= aslr_offset;
    }

    uint64_t cur_bottom = MMAP_BOTTOM_LIMIT;
    uint64_t best_addr = 0;

    vma_t* curr = list;
    while (curr) {
        if (curr->end <= MMAP_BOTTOM_LIMIT) {
            curr = curr->next;
            continue;
        }

        if (curr->start >= mmap_top) {
            break;
        }

        if (curr->start > cur_bottom) {
            uint64_t gap = curr->start - cur_bottom;
            if (gap >= len) {
                best_addr = curr->start - len;
            }
        }

        if (curr->end > cur_bottom) {
            cur_bottom = curr->end;
        }
        if (cur_bottom >= mmap_top) {
            break;
        }

        curr = curr->next;
    }

    if (cur_bottom < mmap_top && (mmap_top - cur_bottom) >= len) {
        uint64_t candidate = mmap_top - len;
        if (candidate > best_addr) {
            best_addr = candidate;
        }
    }

    return best_addr;
}

/* Puts a new area into the list, at `vma->start` or, if that is 0, where there is room. 0 or -ENOMEM. */
int vma_add(process_t* proc, vma_t* vma) {
    const uint64_t flags = irq_save();
    vma_t* head = vma_head(proc);
    int rc = -ENOMEM;
    if (!vma->start) {
        const uint64_t len = vma->end;
        vma->start = vma_find_free_gap(proc, len);
        vma->end = vma->start + len;
    }
    if (vma->start && vma_insert(&head, vma) == 0) {
        set_head(proc, head);
        rc = 0;
    }
    irq_restore(flags);
    return rc;
}

/* Cuts the area around `at` in two, so that one begins there. Interrupts are off. */
static int split_at(process_t* proc, uint64_t at) {
    vma_t* vma = vma_find(proc, at);
    if (!vma || vma->start == at) return 0;
    const uint64_t shift = at - vma->start;
    vma_t* right = vma_create(at, vma->end, vma->prot, vma->flags, vma->file, vma->offset + shift,
                              vma->file_size > shift ? vma->file_size - shift : 0);
    if (!right) return -ENOMEM;
    vma_set_file_path(right, vma->file_path);
    if (vma->file_size > shift) vma->file_size = shift;
    vma->file_id = 0;
    vma->end = at;
    right->next = vma->next;
    vma->next = right;
    return 0;
}

int vma_unmap_range(process_t* proc, uint64_t start, uint64_t len) {
    if (!proc || len == 0) return -EINVAL;
    if (start & 0xFFFULL) return -EINVAL;
    len = (len + 4095) & ~4095ULL;
    uint64_t end = start + len;
    if (end < start || end > 0x0000800000000000ULL || start < 0x1000) return -EINVAL;

    /* 1. Nobody gets a page there any more, and the place is not given away yet */
    uint64_t flags = irq_save();
    if (split_at(proc, start) != 0 || split_at(proc, end) != 0) {
        irq_restore(flags);
        return -ENOMEM;
    }
    for (vma_t* v = vma_head(proc); v; v = v->next) {
        if (v->start < start || v->end > end) continue;
        v->prot = 0;
        v->flags |= VMA_FLAG_GOING;
    }
    irq_restore(flags);

    /* 2. Take the pages away, which can take long */
    for (uint64_t va = start; va < end; va += 4096) {
        vmm_unmap_user_page(&proc->as, va);
    }

    /* 3. Take the areas out of the list, and free them when nobody can find them */
    vma_t* gone = NULL;
    flags = irq_save();
    vma_t* head = vma_head(proc);
    for (vma_t** at = &head; *at;) {
        vma_t* v = *at;
        if (v->start < start || v->end > end || !(v->flags & VMA_FLAG_GOING)) {
            at = &v->next;
            continue;
        }
        *at = v->next;
        v->next = gone;
        gone = v;
    }
    set_head(proc, head);
    irq_restore(flags);
    vma_free_list(gone);
    return 0;
}

/* Is this a shared mapping whose file system wants to know of the first write to a page? */
int vma_maps_cache(const vma_t* v) {
    return v && (v->flags & VMA_FLAG_SHARED) && v->file && v->file->ops && v->file->ops->map_shared;
}

static void sync_pte(process_t* proc, uint64_t va, uint32_t vprot) {
    address_space_t* as = &proc->as;
    uint64_t pml4_idx = (va >> 39) & 0x1FFULL;
    uint64_t pdpt_idx = (va >> 30) & 0x1FFULL;
    uint64_t pd_idx   = (va >> 21) & 0x1FFULL;
    uint64_t pt_idx   = (va >> 12) & 0x1FFULL;
    if (pml4_idx >= 256) return;
    if (!(as->pml4[pml4_idx] & PAGE_PRESENT)) return;
    uint64_t* pdpt = (uint64_t*) P2V(as->pml4[pml4_idx] & ~0xFFFULL);
    if (!(pdpt[pdpt_idx] & PAGE_PRESENT)) return;
    uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);
    if (!(pd[pd_idx] & PAGE_PRESENT)) return;
    uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);
    uint64_t pte = pt[pt_idx];
    if (!(pte & PAGE_PRESENT)) return;

    uint64_t frame_phys = pte & ~0xFFFULL & ~(1ULL << 63);
    uint64_t cow_bit = pte & PTE_COW;
    uint64_t new_flags = PAGE_PRESENT;
    if (vprot != 0) {
        new_flags |= PAGE_USER;
        if ((vprot & VMA_PROT_WRITE) && !cow_bit) {
            /* A private page that was read-only until now may still be shared with another
               process (after fork, or a page of the same program): copy it on the first write */
            vma_t* v = vma_find(proc, va);
            if (pmm_refcount(frame_phys) > 1 && !(v && (v->flags & (VMA_FLAG_SHARED | VMA_FLAG_DEVICE)))) {
                cow_bit = PTE_COW;
            } else if (vma_maps_cache(v)) {
                /* stays read-only: the first write tells the file system */
            } else {
                new_flags |= PAGE_WRITE;
            }
        }
        if (!(vprot & VMA_PROT_EXEC)) {
            new_flags |= PAGE_NX;
        }
    } else {
        /* PROT_NONE: clear PAGE_USER so any Ring 3 access faults while preserving
           PAGE_PRESENT so vmm_destroy_address_space / munmap still unrefs the frame */
        new_flags |= PAGE_NX;
    }
    pt[pt_idx] = frame_phys | new_flags | cow_bit;
    invlpg_page(va);
}

static void vma_sync_ptes(process_t* proc, uint64_t start, uint64_t end, uint32_t vprot) {
    if (!proc->as.pml4) return;
    for (uint64_t va = start; va < end; va += 4096ULL) {
        const uint64_t flags = irq_save();
        sync_pte(proc, va, vprot);
        irq_restore(flags);
    }
}

int vma_mprotect(process_t* proc, uint64_t start, uint64_t len, int prot) {
    if (!proc || len == 0) return -EINVAL;
    if (start & 0xFFFULL) return -EINVAL;
    if (prot & ~(0x1 | 0x2 | 0x4)) return -EINVAL;
    len = (len + 4095) & ~4095ULL;
    uint64_t end = start + len;
    if (end < start || end > 0x0000800000000000ULL || start < 0x1000) return -EINVAL;

    /* Strict W^X policy: disallow simultaneous PROT_WRITE and PROT_EXEC */
    if ((prot & 0x2) && (prot & 0x4)) {
        if (proc->agent_id > 0) {
            agent_audit_log(proc->agent_id, AUDIT_EVENT_DENIED, "mprotect: W^X violation (PROT_WRITE|PROT_EXEC)");
        }
        return -EACCES;
    }

    for (uint64_t check = start; check < end;) {
        char path[sizeof(((vma_t*)0)->file_path)];
        const uint64_t cf = irq_save();
        const vma_t* v = vma_find(proc, check);
        const uint32_t vflags = v ? v->flags : 0;
        if (v) {
            check = v->end;
            if (vflags & VMA_FLAG_FILE) memcpy(path, v->file_path, sizeof(path));
        }
        irq_restore(cf);
        if (!v || (vflags & VMA_FLAG_GOING)) return -ENOMEM;
#ifndef MYOS_MUTATE_MMAP_RIGHTS
        if ((prot & 0x2) && (vflags & VMA_FLAG_NOWRITE)) return -EACCES;
#endif
        if ((prot & 0x2) && (vflags & VMA_FLAG_VDSO)) return -EACCES;
        /* Inside an agent, adding PROT_EXEC to a file-backed VMA requires CAP_EXEC */
        if ((prot & 0x4) && proc->agent_id > 0 && (vflags & VMA_FLAG_FILE)) {
            if (!path[0]) {
                agent_audit_log(proc->agent_id, AUDIT_EVENT_DENIED, "mprotect_exec: untracked file");
                return -EACCES;
            }
            if (agent_check_access(proc, CAP_EXEC, path, "mprotect_exec") < 0) {
                return -EACCES;
            }
        }
    }

    uint32_t vprot = 0;
    if (prot & 0x1) vprot |= VMA_PROT_READ;
    if (prot & 0x2) vprot |= VMA_PROT_WRITE;
    if (prot & 0x4) vprot |= VMA_PROT_EXEC;

    const uint64_t flags = irq_save();
    if (split_at(proc, start) != 0 || split_at(proc, end) != 0) {
        irq_restore(flags);
        return -ENOMEM;
    }
    for (vma_t* v = vma_head(proc); v; v = v->next) {
        if (v->start < start || v->end > end || (v->flags & VMA_FLAG_GOING)) continue;
        /* Another thread may have put something else there since the check above */
        if ((prot & 0x2) && (v->flags & (VMA_FLAG_VDSO | VMA_FLAG_NOWRITE))) continue;
        v->prot = vprot;
        v->file_id = 0; /* its pages may differ from the file from now on */
    }
    irq_restore(flags);

    /* Synchronize hardware page table entries & flush TLB */
    vma_sync_ptes(proc, start, end, vprot);

    return 0;
}
