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

vma_t* vma_find(process_t* proc, uint64_t addr) {
    if (!proc) return NULL;
    vma_t* curr = proc->vma_list;
    while (curr) {
        if (curr->start <= addr && addr < curr->end) {
            return curr;
        }
        curr = curr->next;
    }
    return NULL;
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

int vma_share_file_page(process_t* proc, vma_t* vma, uint64_t page_va) {
    if (!vma->file_id || (vma->prot & VMA_PROT_WRITE)) return -1;
    uint64_t off = page_va - vma->start;
    int rc = -1;
    uint64_t flags = irq_save();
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
    vma_t* curr = proc->vma_list;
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
    return proc ? vma_find_free_gap_in(proc->vma_list, proc->aslr_mmap_offset, len) : 0;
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

int vma_unmap_range(process_t* proc, uint64_t start, uint64_t len) {
    if (!proc || len == 0) return -EINVAL;
    if (start & 0xFFFULL) return -EINVAL;
    len = (len + 4095) & ~4095ULL;
    uint64_t end = start + len;
    if (end < start || end > 0x0000800000000000ULL || start < 0x1000) return -EINVAL;

    for (uint64_t va = start; va < end; va += 4096) {
        vmm_unmap_user_page(&proc->as, va);
    }

    if (proc->group && proc->group->vma_list) {
        proc->vma_list = proc->group->vma_list;
    }

    vma_t** curr_ptr = &proc->vma_list;
    while (*curr_ptr) {
        vma_t* vma = *curr_ptr;
        if (vma->end <= start || vma->start >= end) {
            curr_ptr = &vma->next;
            continue;
        }

        if (start <= vma->start && end >= vma->end) {
            *curr_ptr = vma->next;
            if (vma->file) vnode_unref(vma->file);
            kfree(vma);
            continue;
        }

        if (vma->start < start && vma->end <= end) {
            vma->end = start;
            if (vma->file_size > (vma->end - vma->start)) {
                vma->file_size = vma->end - vma->start;
            }
            curr_ptr = &vma->next;
            continue;
        }

        if (vma->start >= start && vma->end > end) {
            uint64_t shift = end - vma->start;
            vma->start = end;
            vma->offset += shift;
            if (vma->file_size > shift) {
                vma->file_size -= shift;
            } else {
                vma->file_size = 0;
            }
            curr_ptr = &vma->next;
            continue;
        }

        if (vma->start < start && vma->end > end) {
            uint64_t orig_end = vma->end;
            uint64_t shift = end - vma->start;
            uint64_t r_offset = vma->offset + shift;
            uint64_t r_fsize = (vma->file_size > shift) ? (vma->file_size - shift) : 0;

            vma->end = start;
            if (vma->file_size > (vma->end - vma->start)) {
                vma->file_size = vma->end - vma->start;
            }

            vma_t* right = vma_create(end, orig_end, vma->prot, vma->flags,
                                      vma->file, r_offset, r_fsize);
            if (!right) return -ENOMEM;
            vma_set_file_path(right, vma->file_path);
            right->next = vma->next;
            vma->next = right;
            curr_ptr = &right->next;
            continue;
        }
    }

    if (proc->group) {
        proc->group->vma_list = proc->vma_list;
    }

    return 0;
}

static void vma_sync_ptes(process_t* proc, uint64_t start, uint64_t end, uint32_t vprot) {
    address_space_t* as = &proc->as;
    if (!as->pml4) return;
    for (uint64_t va = start; va < end; va += 4096ULL) {
        uint64_t pml4_idx = (va >> 39) & 0x1FFULL;
        uint64_t pdpt_idx = (va >> 30) & 0x1FFULL;
        uint64_t pd_idx   = (va >> 21) & 0x1FFULL;
        uint64_t pt_idx   = (va >> 12) & 0x1FFULL;
        if (pml4_idx >= 256) break;
        if (!(as->pml4[pml4_idx] & PAGE_PRESENT)) continue;
        uint64_t* pdpt = (uint64_t*) P2V(as->pml4[pml4_idx] & ~0xFFFULL);
        if (!(pdpt[pdpt_idx] & PAGE_PRESENT)) continue;
        uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);
        if (!(pd[pd_idx] & PAGE_PRESENT)) continue;
        uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);
        uint64_t pte = pt[pt_idx];
        if (!(pte & PAGE_PRESENT)) continue;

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

    if (proc->group && proc->group->vma_list) {
        proc->vma_list = proc->group->vma_list;
    }

    uint64_t check = start;
    while (check < end) {
        vma_t* v = vma_find(proc, check);
        if (!v) return -ENOMEM;
        if ((prot & 0x2) && (v->flags & VMA_FLAG_VDSO)) return -EACCES;
        /* Inside an agent, adding PROT_EXEC to a file-backed VMA requires CAP_EXEC */
        if ((prot & 0x4) && proc->agent_id > 0 && (v->flags & VMA_FLAG_FILE)) {
            if (!v->file_path[0]) {
                agent_audit_log(proc->agent_id, AUDIT_EVENT_DENIED, "mprotect_exec: untracked file");
                return -EACCES;
            }
            if (agent_check_access(proc, CAP_EXEC, v->file_path, "mprotect_exec") < 0) {
                return -EACCES;
            }
        }
        check = v->end;
    }

    uint32_t vprot = 0;
    if (prot & 0x1) vprot |= VMA_PROT_READ;
    if (prot & 0x2) vprot |= VMA_PROT_WRITE;
    if (prot & 0x4) vprot |= VMA_PROT_EXEC;

    vma_t** curr_ptr = &proc->vma_list;
    while (*curr_ptr) {
        vma_t* vma = *curr_ptr;
        if (vma->end <= start || vma->start >= end) {
            curr_ptr = &vma->next;
            continue;
        }

        vma->file_id = 0; /* its pages may differ from the file from now on */
        if (start <= vma->start && end >= vma->end) {
            vma->prot = vprot;
            curr_ptr = &vma->next;
            continue;
        }

        if (vma->start < start && vma->end <= end) {
            uint64_t mid = start;
            uint64_t shift = mid - vma->start;
            uint64_t orig_fsize = vma->file_size;
            uint64_t r_offset = vma->offset + shift;
            uint64_t r_fsize = (orig_fsize > shift) ? (orig_fsize - shift) : 0;

            uint64_t orig_end = vma->end;
            vma->end = mid;
            if (vma->file_size > shift) vma->file_size = shift;

            vma_t* right = vma_create(mid, orig_end, vprot, vma->flags, vma->file, r_offset, r_fsize);
            if (!right) return -ENOMEM;
            vma_set_file_path(right, vma->file_path);
            right->next = vma->next;
            vma->next = right;
            curr_ptr = &right->next;
            continue;
        }

        if (vma->start >= start && vma->end > end) {
            uint64_t mid = end;
            uint64_t shift = mid - vma->start;
            uint64_t orig_fsize = vma->file_size;
            uint32_t orig_prot = vma->prot;
            uint64_t r_offset = vma->offset + shift;
            uint64_t r_fsize = (orig_fsize > shift) ? (orig_fsize - shift) : 0;

            uint64_t orig_end = vma->end;
            vma->end = mid;
            vma->prot = vprot;
            if (vma->file_size > shift) vma->file_size = shift;

            vma_t* right = vma_create(mid, orig_end, orig_prot, vma->flags, vma->file, r_offset, r_fsize);
            if (!right) return -ENOMEM;
            vma_set_file_path(right, vma->file_path);
            right->next = vma->next;
            vma->next = right;
            curr_ptr = &right->next;
            continue;
        }

        if (vma->start < start && vma->end > end) {
            uint64_t mid1 = start;
            uint64_t mid2 = end;

            uint64_t orig_end = vma->end;
            uint32_t orig_prot = vma->prot;
            uint32_t orig_flags = vma->flags;
            uint64_t orig_fsize = vma->file_size;
            struct vnode* f = vma->file;

            uint64_t shift1 = mid1 - vma->start;
            uint64_t shift2 = mid2 - vma->start;

            uint64_t mid_fsize = 0;
            if (orig_fsize > shift1) {
                uint64_t avail = orig_fsize - shift1;
                uint64_t span = shift2 - shift1;
                mid_fsize = (avail < span) ? avail : span;
            }
            uint64_t right_fsize = (orig_fsize > shift2) ? (orig_fsize - shift2) : 0;

            vma->end = mid1;
            if (vma->file_size > shift1) vma->file_size = shift1;

            vma_t* mid_vma = vma_create(mid1, mid2, vprot, orig_flags, f, vma->offset + shift1, mid_fsize);
            vma_t* right_vma = vma_create(mid2, orig_end, orig_prot, orig_flags, f, vma->offset + shift2, right_fsize);
            if (!mid_vma || !right_vma) {
                if (mid_vma) { if (mid_vma->file) vnode_unref(mid_vma->file); kfree(mid_vma); }
                if (right_vma) { if (right_vma->file) vnode_unref(right_vma->file); kfree(right_vma); }
                return -ENOMEM;
            }
            vma_set_file_path(mid_vma, vma->file_path);
            vma_set_file_path(right_vma, vma->file_path);

            right_vma->next = vma->next;
            mid_vma->next = right_vma;
            vma->next = mid_vma;
            curr_ptr = &right_vma->next;
            continue;
        }
    }

    if (proc->group) {
        proc->group->vma_list = proc->vma_list;
    }

    /* Synchronize hardware page table entries & flush TLB */
    vma_sync_ptes(proc, start, end, vprot);

    return 0;
}
