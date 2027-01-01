#include "paging.h"
#include "clock.h"
#include "trace.h"
#include "idt.h"
#include "vga.h"
#include "scheduler.h"
#include "serial.h"
#include "vma.h"
#include "process.h"
#include "uaccess.h"
#include "pmm.h"
#include "vmm.h"
#include "vfs.h"
#include "signal.h"
#include "tmpfs.h"
#include "kstack.h"
#include "kmutex.h"
#include "bcache.h"
#include "io.h"
#include "kheap.h"
#include "timer.h"

extern void paging_flush(uint64_t pml4_phys);
extern void invlpg_page(uint64_t vaddr);

int smep_enabled = 0;
int smap_enabled = 0;

static volatile int test_smap_active = 0;
static volatile int test_smap_fault_occurred = 0;
static volatile uint64_t test_smap_resume_rip = 0;

static volatile int test_smep_active = 0;
static volatile int test_smep_fault_occurred = 0;
static volatile uint64_t test_smep_resume_rip = 0;

/*
 * What a process gets when the kernel touches its memory during a system call and no
 * frame can be allocated. The process may hold kernel mutexes and buffers at that point,
 * so it cannot end there. The access goes to one of two shared pages instead (all zero
 * for reads, a write-only sink for writes), and a pending SIGKILL ends the process when
 * the system call returns. It never sees the contents.
 */
static uint64_t s_zero_frame, s_sink_frame;

static int map_scratch_page(process_t* proc, uint64_t page_va, int is_write) {
    if (!s_sink_frame) return -1;
    uint64_t flags = irq_save();
    vmm_unmap_user_page(&proc->as, page_va);
    address_space_t as = proc->as;
    as.agent_id = 0; /* the tables come from the reserve, not from the agent's budget */
    pmm_set_emergency(1);
    /* Threads of this process can see the page until they end: not what others wrote there */
    if (is_write) memset(P2V(s_sink_frame), 0, FRAME_SIZE);
    int rc = vmm_map_page(&as, page_va, is_write ? s_sink_frame : s_zero_frame,
                          PAGE_PRESENT | PAGE_USER | PAGE_NX | (is_write ? PAGE_WRITE : PTE_COW));
    pmm_set_emergency(0);
    invlpg_page(page_va);
    irq_restore(flags);
    return rc;
}

#if CONFIG_OOM_LARGEST
/*
 * Make room for a page fault in user mode by ending the largest process. Returns 1 when
 * there is memory again, 0 if the caller itself is the one to end. Process 1 is never chosen.
 */
static int oom_make_room(process_t* me) {
    process_t* victim = 0;
    uint64_t most = 0, flags = irq_save();
    for (int i = 1; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (p->pid == 1 || (p->state != PROC_READY && p->state != PROC_WAITING) || p->exiting || !p->as.pml4) continue;
        uint64_t pages = vmm_resident_pages(&p->as);
        if (pages > most || (pages == most && p == me)) victim = p, most = pages;
    }
    if (!victim || victim == me) {
        irq_restore(flags);
        return 0;
    }
    if (!(victim->sig_pending & sigmask(SIGKILL))) {
        kprintf("Out of memory: ending %s (pid %d)\n", victim->name, victim->pid);
        sig_send(victim, SIGKILL);
    }
    irq_restore(flags);
    uint32_t start = timer_get_ticks();
    while (timer_get_ticks() - start < 200) {
        scheduler_yield();
        if (pmm_can_allocate(8)) return 1;
        asm volatile ("sti; hlt");
    }
    return 0;
}
#endif

static void page_fault_out_of_memory(struct registers* regs, int in_uaccess, uint64_t page_va) {
    if (in_uaccess) {
        regs->rip = (uint64_t)copy_user_fault;
        return;
    }
    process_t* proc = scheduler_current();
#if CONFIG_OOM_LARGEST
    if ((regs->cs & 3) == 3 && !(proc->sig_pending & sigmask(SIGKILL)) && oom_make_room(proc)) return; /* fault again */
#endif
    kprintf("Out of memory: ending %s (pid %d)\n", proc->name, proc->pid);
    if ((regs->cs & 3) == 0 && map_scratch_page(proc, page_va, (regs->err_code & 2) != 0) == 0) {
        sig_send(proc, SIGKILL);
        return;
    }
    scheduler_exit_current(139);
}

enum { FAULT_DONE, FAULT_BUS, FAULT_ACCESS, FAULT_NO_MEMORY };

/* Another thread can have unmapped the area meanwhile, or changed what may be done with it. Interrupts are off. */
static int area_changed(process_t* proc, const vma_t* vma, uint64_t page_va) {
    const vma_t* now = vma_find(proc, page_va);
    return !now || now->prot != vma->prot || now->file != vma->file || now->flags != vma->flags ||
           now->offset + (page_va - now->start) != vma->offset + (page_va - vma->start);
}

/* Brings the page for an address into the program. `vma` is a copy: this can wait for the disk. */
static int demand_page(process_t* proc, const vma_t* vma, uint64_t faulting_addr, int write, int from_usermode, int in_uaccess) {
    uint64_t page_va = faulting_addr & ~0xFFFULL;
    uint64_t off_in_vma = page_va - vma->start;
    uint64_t file_offset = vma->offset + off_in_vma;

#if CONFIG_VDSO
    if (vma->flags & VMA_FLAG_VDSO) {
        const uint64_t frame = vdso_frame(file_offset / FRAME_SIZE);
        const uint64_t rights = PAGE_PRESENT | PAGE_USER | (vma->prot & VMA_PROT_EXEC ? 0 : PAGE_NX)
#ifdef MYOS_MUTATE_VDSO_WRITE
            | PAGE_WRITE
#endif
            ;
        const uint64_t f = irq_save();
        int rc = FAULT_DONE;
        if (!area_changed(proc, vma, page_va) && vmm_virt_to_phys(&proc->as, page_va) == 0) {
            pmm_ref(frame);
            if (vmm_map_page(&proc->as, page_va, frame, rights) != 0) {
                pmm_unref(frame);
                rc = FAULT_NO_MEMORY;
            }
        }
        irq_restore(f);
        return rc;
    }
#endif

    /* Handle tmpfs files */
    if ((vma->flags & VMA_FLAG_FILE) && vma->file && tmpfs_is_tmpfs_vnode(vma->file)) {
        tmpfs_node_t* tnode = (tmpfs_node_t*) vma->file->fs_data;
        uint64_t cur_size = tnode ? tnode->size : vma->file->size;
        if ((off_in_vma < vma->file_size || (vma->flags & VMA_FLAG_SHARED)) && file_offset >= cur_size) {
            if (from_usermode) {
                return FAULT_BUS;
            }
            if (in_uaccess) {
                return FAULT_ACCESS;
            }
        }

        if (vma->flags & VMA_FLAG_SHARED) {
            uint64_t pte_flags = PAGE_PRESENT | PAGE_USER;
            if (vma->prot & VMA_PROT_WRITE) pte_flags |= PAGE_WRITE;
            if (!(vma->prot & VMA_PROT_EXEC)) pte_flags |= PAGE_NX;
            if (tmpfs_map_shared_page(tnode, file_offset, &proc->as, page_va, pte_flags) != 0) {
                if (from_usermode) {
                    return FAULT_BUS;
                }
                return FAULT_NO_MEMORY;
            }

            invlpg_page(page_va);
            const uint64_t f = irq_save();
            if (area_changed(proc, vma, page_va)) vmm_unmap_user_page(&proc->as, page_va);
            irq_restore(f);
            return FAULT_DONE;
        }
    }

    if (vma_maps_cache(vma)) {
        uint64_t rights = PAGE_PRESENT | PAGE_USER | (vma->prot & VMA_PROT_EXEC ? 0 : PAGE_NX);
        if (vma->prot & VMA_PROT_WRITE) rights |= PAGE_WRITE;
        const int rc = vma->file->ops->map_shared(vma->file, file_offset, proc, page_va, rights, write);
        if (rc == 0) {
            const uint64_t f = irq_save();
            if (area_changed(proc, vma, page_va)) vmm_unmap_user_page(&proc->as, page_va);
            invlpg_page(page_va);
            irq_restore(f);
            return FAULT_DONE;
        }
        if (rc == -ENOMEM) return FAULT_NO_MEMORY;
        return from_usermode ? FAULT_BUS : FAULT_ACCESS;
    }

#if CONFIG_SHARE_FILE_PAGES
    if (vma_share_file_page(proc, vma, page_va) == 0) {
        invlpg_page(page_va);
        return FAULT_DONE;
    }
#endif

    int stack = (vma->flags & VMA_FLAG_STACK) != 0;
    int owner = proc->agent_id;
#ifdef MYOS_MUTATE_MEM_STACK
    if (stack) owner = 0;
#endif
#ifdef MYOS_MUTATE_MEM_DEMAND
    if (!stack) owner = 0;
#endif
    uint64_t frame_phys = pmm_alloc_agent_frame(owner, stack ? "memory: user stack growth"
                                                           : "memory: demand page");
    if (!frame_phys) {
        serial_printf("[pf] OOM: cannot allocate frame for PID %d\n", proc->pid);
        return FAULT_NO_MEMORY;
    }

    uint8_t* page_ptr = (uint8_t*) P2V(frame_phys);
    memset(page_ptr, 0, 4096);

    if ((vma->flags & VMA_FLAG_FILE) && vma->file) {
        if (page_va < vma->start + vma->file_size) {
            uint32_t to_read = 4096;
            if (off_in_vma + to_read > vma->file_size) {
                to_read = (uint32_t)(vma->file_size - off_in_vma);
            }
            if (vma->file->ops && vma->file->ops->read) {
                vma->file->ops->read(vma->file, file_offset, page_ptr, to_read);
            }
        }
    }

    uint64_t pte_flags = PAGE_PRESENT | PAGE_USER;
    if (vma->prot & VMA_PROT_WRITE) pte_flags |= PAGE_WRITE;
    if (!(vma->prot & VMA_PROT_EXEC)) pte_flags |= PAGE_NX;

    uint64_t mf = irq_save();
    if (area_changed(proc, vma, page_va)) {
        irq_restore(mf);
        pmm_unref(frame_phys);
        return FAULT_DONE; /* the program comes here again if it still wants the page */
    }
    if (vmm_virt_to_phys(&proc->as, page_va) != 0) {
        /* Racing sibling thread mapped this page while we were reading from disk */
        irq_restore(mf);
        pmm_unref(frame_phys);
        invlpg_page(page_va);
        return FAULT_DONE;
    }
    if (vmm_map_page(&proc->as, page_va, frame_phys, pte_flags) != 0) {
        irq_restore(mf);
        pmm_unref(frame_phys);
        return FAULT_NO_MEMORY;
    }

    invlpg_page(page_va);
    irq_restore(mf);
    return FAULT_DONE;
}

static void handle_page_fault(struct registers* regs) {
    uint64_t faulting_addr;
    asm volatile ("mov %%cr2, %0" : "=r"(faulting_addr));

    int from_usermode = (regs->cs & 0x3) == 3;
    uint64_t err = regs->err_code;
    process_t* proc = scheduler_current();

    if (proc && is_kstack_guard_fault(faulting_addr, proc)) {
        if (kmutex_any_held_by_current()) {
            serial_printf("*** KERNEL PANIC: kernel stack overflow in pid %d (syscall %lu) with locks held! ***\n",
                          proc->pid, (unsigned long)proc->current_syscall);
            kprintf("\n*** KERNEL PANIC: kernel stack overflow in pid %d (syscall %lu) with locks held! ***\nSystem halted.\n",
                    proc->pid, (unsigned long)proc->current_syscall);
            asm volatile ("cli");
            for (;;) asm volatile ("hlt");
        }
        kstack_report(proc, regs->rsp);
        serial_printf("kernel stack overflow in pid %d (syscall %lu)\n",
                      proc->pid, (unsigned long)proc->current_syscall);
        scheduler_exit_current(139);
        return;
    }

    /* CR2 is now safely captured in faulting_addr; re-enable interrupts if caller had IF=1
       so demand-paging file I/O and kmutex_lock run with interrupts enabled */
    if (regs->rflags & 0x200) {
        asm volatile ("sti");
    }

    int in_uaccess = ((uint64_t)regs->rip >= (uint64_t)copy_user_start && (uint64_t)regs->rip < (uint64_t)copy_user_end) ||
                     ((uint64_t)regs->rip >= (uint64_t)copy_user_start2 && (uint64_t)regs->rip < (uint64_t)copy_user_end2);

    /* 1. COW write fault (atomic against sibling threads sharing proc->as) */
    if ((err & 1) && (err & 2) && proc && !proc->is_kernel_task && faulting_addr < 0x0000800000000000ULL) {
        uint64_t cow_flags = irq_save();
        uint64_t pml4_idx = (faulting_addr >> 39) & 0x1FFULL;
        uint64_t pdpt_idx = (faulting_addr >> 30) & 0x1FFULL;
        uint64_t pd_idx   = (faulting_addr >> 21) & 0x1FFULL;
        uint64_t pt_idx   = (faulting_addr >> 12) & 0x1FFULL;

        if (pml4_idx < 256 && (proc->as.pml4[pml4_idx] & PAGE_PRESENT)) {
            uint64_t* pdpt = (uint64_t*) P2V(proc->as.pml4[pml4_idx] & ~0xFFFULL);
            if (pdpt[pdpt_idx] & PAGE_PRESENT) {
                uint64_t* pd = (uint64_t*) P2V(pdpt[pdpt_idx] & ~0xFFFULL);
                if (pd[pd_idx] & PAGE_PRESENT) {
                    uint64_t* pt = (uint64_t*) P2V(pd[pd_idx] & ~0xFFFULL);
                    uint64_t pte = pt[pt_idx];

                    if ((pte & PAGE_PRESENT) && (pte & PTE_COW)) {
                        uint64_t old_frame = pte & ~0xFFFULL & ~(1ULL << 63);
                        uint16_t rc = pmm_refcount(old_frame);
                        uint64_t flags = (pte & 0xFFFULL & ~PTE_COW) | PAGE_WRITE;
                        uint64_t nx = pte & (1ULL << 63);

                        if (rc <= 1) {
                            pt[pt_idx] = old_frame | flags | nx;
                        } else {
#ifdef MYOS_CANARY_COW_NOCOPY
                            /* Deliberate canary bug: grant write access without copying COW frame */
                            pt[pt_idx] = old_frame | flags | nx;
#else
                            int owner = proc->agent_id;
#ifdef MYOS_MUTATE_MEM_COW
                            owner = 0;
#endif
                            uint64_t new_frame = pmm_alloc_agent_frame(owner, "memory: COW copy");
                            if (!new_frame) {
                                irq_restore(cow_flags);
                                serial_printf("[pf] OOM during COW write fault for PID %d\n", proc->pid);
                                page_fault_out_of_memory(regs, in_uaccess, faulting_addr & ~0xFFFULL);
                                return;
                            }
                            const uint8_t* src_ptr = (const uint8_t*) P2V(old_frame);
                            uint8_t* dst_ptr = (uint8_t*) P2V(new_frame);
                            for (int i = 0; i < 4096; i++) dst_ptr[i] = src_ptr[i];

                            pmm_unref(old_frame);
                            pt[pt_idx] = new_frame | flags | nx;
#endif
                        }

                        invlpg_page(faulting_addr & ~0xFFFULL);
                        irq_restore(cow_flags);
                        return; /* Handled COW */
                    } else if ((pte & PAGE_PRESENT) && (pte & PAGE_WRITE)) {
                        /* Sibling thread already resolved COW fault */
                        invlpg_page(faulting_addr & ~0xFFFULL);
                        irq_restore(cow_flags);
                        return;
                    }
                }
            }
        }
        irq_restore(cow_flags);
    }

    /* 2. Demand Paging & Stack Growth */
    int first_write = 0; /* to a page of a shared file that is there, but read-only */
    if ((err & 3) == 3 && proc && !proc->is_kernel_task) {
        const uint64_t f = irq_save();
        first_write = vma_maps_cache(vma_find(proc, faulting_addr));
        irq_restore(f);
    }
    if ((!(err & 1) || first_write) && proc && !proc->is_kernel_task) {
        if (faulting_addr >= USER_STACK_BOTTOM && faulting_addr < USER_STACK_TOP) {
            vma_grow_stack(proc, faulting_addr);
        }

        vma_t area;
        if (vma_get(proc, faulting_addr, &area)) {
            const int allowed = (err & 0x2) ? (area.prot & VMA_PROT_WRITE) != 0
                                            : (area.prot & (VMA_PROT_READ | VMA_PROT_EXEC)) != 0;
            const int result = allowed ? demand_page(proc, &area, faulting_addr, (err & 2) != 0, from_usermode, in_uaccess) : -1;
            if (area.file) vnode_unref(area.file); /* first: what follows need not come back */
            switch (result) {
            case FAULT_DONE:
                return;
            case FAULT_BUS:
                sig_send(proc, SIGBUS);
                signal_handle_pending(regs);
                return;
            case FAULT_ACCESS:
                regs->rip = (uint64_t) copy_user_fault;
                return;
            case FAULT_NO_MEMORY:
                page_fault_out_of_memory(regs, in_uaccess, faulting_addr & ~0xFFFULL);
                return;
            }
        }
    }

    if (test_smap_active && !(regs->err_code & 0x4)) {
        test_smap_fault_occurred = 1;
        test_smap_active = 0;
        serial_printf("[cpu-harden-test] SMAP fault intercepted: kernel touched user addr 0x%lx with AC=0 (err=0x%lx, rip=0x%lx)\n",
                      faulting_addr, regs->err_code, regs->rip);
        regs->rip = test_smap_resume_rip;
        return;
    }

    if (test_smep_active && !(regs->err_code & 0x4)) {
        test_smep_fault_occurred = 1;
        test_smep_active = 0;
        serial_printf("[cpu-harden-test] SMEP fault intercepted: kernel executed user code at 0x%lx (err=0x%lx, rip=0x%lx)\n",
                      faulting_addr, regs->err_code, regs->rip);
        regs->rip = test_smep_resume_rip;
        return;
    }

    if (in_uaccess) {
        regs->rip = (uint64_t) copy_user_fault;
        return;
    }

    /* 3. Unhandled Fault -> terminate process or panic */
    serial_printf("\n*** PAGE FAULT at 0x%lx (err=0x%lx, %s, %s, rip=0x%lx) ***\n",
                  (unsigned long)faulting_addr, (unsigned long)regs->err_code,
                  (regs->err_code & 0x4) ? "user-mode" : "kernel-mode",
                  (regs->err_code & 0x2) ? "write" : "read",
                  (unsigned long)regs->rip);

    serial_printf("[pf-regs] rax=%016lx rbx=%016lx rcx=%016lx rdx=%016lx rsi=%016lx rdi=%016lx rbp=%016lx rsp=%016lx r8=%016lx r9=%016lx r10=%016lx r11=%016lx rip=%016lx cs=%016lx cr2=%016lx\n",
                  regs->rax, regs->rbx, regs->rcx, regs->rdx, regs->rsi, regs->rdi, regs->rbp, regs->rsp,
                  regs->r8, regs->r9, regs->r10, regs->r11, regs->rip, regs->cs, faulting_addr);

    if (proc && !proc->is_kernel_task) {
        const uint64_t lf = irq_save();
        const vma_t* vma = vma_find(proc, faulting_addr);
        if (!vma) {
            serial_printf("[pf] PID %d (%s) page fault at 0x%lx (rip=0x%lx, err=0x%lx): outside any VMA\n",
                          proc->pid, proc->name, (unsigned long)faulting_addr, (unsigned long)regs->rip, (unsigned long)err);
            serial_printf("Process %d terminated (page fault at 0x%08x, outside any VMA).\n", proc->pid, (uint32_t)faulting_addr);
        } else {
            serial_printf("[pf] PID %d (%s) page fault at 0x%lx: protection violation in VMA [0x%lx-0x%lx prot=0x%x]\n",
                          proc->pid, proc->name, (unsigned long)faulting_addr,
                          (unsigned long)vma->start, (unsigned long)vma->end, vma->prot);
        }
        irq_restore(lf);
    }

    if (from_usermode) {
        if (proc) {
            proc->fault_addr = faulting_addr;
            if ((proc->sig_blocked & sigmask(SIGSEGV)) ||
                proc->sig_actions[SIGSEGV].sa_handler == SIG_IGN) {
                /* Fault while SIGSEGV blocked/ignored (e.g., fault inside handler) -> fatal force-kill */
                proc->sig_actions[SIGSEGV].sa_handler = SIG_DFL;
                proc->sig_blocked &= ~sigmask(SIGSEGV);
            }
            sig_send(proc, SIGSEGV);
        }
        signal_handle_pending(regs);
        return;
    }

    kprintf("\n*** KERNEL PAGE FAULT at 0x%lx (err=0x%lx, rip=0x%lx) ***\n",
            (unsigned long)faulting_addr, (unsigned long)regs->err_code, (unsigned long)regs->rip);
    serial_printf("*** KERNEL PAGE FAULT at 0x%lx (err=0x%lx, rip=0x%lx, cs=0x%lx, rsp=0x%lx, rbp=0x%lx) ***\n",
                  (unsigned long)faulting_addr, (unsigned long)regs->err_code, (unsigned long)regs->rip,
                  (unsigned long)regs->cs, (unsigned long)regs->rsp, (unsigned long)regs->rbp);
    if (regs->rsp >= 0xffff800000000000ULL) {
        uint64_t* stk = (uint64_t*) regs->rsp;
        serial_printf("Stack dump at %p:\n", stk);
        for (int i = 0; i < 20; i++) {
            serial_printf("  [+%02x] %016lx\n", i * 8, stk[i]);
        }
    }
    asm volatile ("cli");
    for (;;) asm volatile ("hlt");
}

int test_smap_behavior(void* user_ptr) {
    if (!smap_enabled) {
        serial_printf("[cpu-harden-test] SMAP not supported by CPU, skipping behavioral fault test\n");
        return 2; /* 2 = SKIPPED */
    }
    if (!user_ptr || (uint64_t)user_ptr < 0x1000 || (uint64_t)user_ptr >= 0x0000800000000000ULL) {
        return -EFAULT;
    }
    uint64_t f = irq_save();
    test_smap_fault_occurred = 0;
    test_smap_active = 1;

    /* Ensure AC=0 */
    asm volatile ("clac" ::: "cc");

    /* Attempt to read user memory from supervisor mode without STAC */
    asm volatile (
        "lea 1f(%%rip), %%rax\n\t"
        "movq %%rax, %0\n\t"
        "movb (%1), %%al\n\t"
        "1:\n\t"
        : "=m"(test_smap_resume_rip)
        : "r"(user_ptr)
        : "rax", "memory"
    );

    test_smap_active = 0;
    int faulted = test_smap_fault_occurred;
    irq_restore(f);
    if (faulted) {
        serial_printf("[cpu-harden-test] PASSED: SMAP hardware fault caught and verified\n");
        return 0;
    } else {
        serial_printf("[cpu-harden-test] FAILED: SMAP did not fault on user memory read\n");
        return -1;
    }
}

int test_smep_behavior(void* user_func) {
    if (!smep_enabled) {
        serial_printf("[cpu-harden-test] SMEP not supported by CPU, skipping behavioral fault test\n");
        return 2; /* 2 = SKIPPED */
    }
    if (!user_func || (uint64_t)user_func < 0x1000 || (uint64_t)user_func >= 0x0000800000000000ULL) {
        return -EFAULT;
    }
    uint64_t f = irq_save();
    test_smep_fault_occurred = 0;
    test_smep_active = 1;

    /* Attempt to execute user page from supervisor mode */
    asm volatile (
        "lea 1f(%%rip), %%rax\n\t"
        "movq %%rax, %0\n\t"
        "jmp *%1\n\t"
        "1:\n\t"
        : "=m"(test_smep_resume_rip)
        : "r"(user_func)
        : "rax", "memory"
    );

    test_smep_active = 0;
    int faulted = test_smep_fault_occurred;
    irq_restore(f);
    if (faulted) {
        serial_printf("[cpu-harden-test] PASSED: SMEP hardware fault caught and verified\n");
        return 0;
    } else {
        serial_printf("[cpu-harden-test] FAILED: SMEP did not fault on jump to user code\n");
        return -1;
    }
}

/* Check CPUID and enable SMEP (Supervisor Mode Execution Prevention) and SMAP (Supervisor Mode Access Prevention) */
static void cpu_enable_smep_smap(void) {
    uint32_t eax, ebx, ecx, edx;
    asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));

    uint64_t cr4;
    asm volatile ("mov %%cr4, %0" : "=r"(cr4));

    if (ebx & (1U << 7)) {
        cr4 |= (1ULL << 20); /* CR4.SMEP (bit 20) */
        smep_enabled = 1;
        kprintf("[cpu] SMEP enabled (CR4.SMEP=1)\n");
    }

    if (ebx & (1U << 20)) {
        cr4 |= (1ULL << 21); /* CR4.SMAP (bit 21) */
        smap_enabled = 1;
        kprintf("[cpu] SMAP enabled (CR4.SMAP=1)\n");
    }

    asm volatile ("mov %0, %%cr4" : : "r"(cr4));
}

static void page_fault_handler(struct registers* regs) {
#if CONFIG_TRACE
    if (static_key(KEY_TRACE)) {
        uint64_t address;
        asm volatile ("mov %%cr2, %0" : "=r"(address));
        TRACE(TR_FAULT, EV_FAULT, address, regs->err_code);
        handle_page_fault(regs);
        TRACE(TR_FAULT, EV_FAULT_END, address, 0);
        return;
    }
#endif
    handle_page_fault(regs);
}

void paging_init(void) {
    /* Reload CR3 with kernel PML4 */
    paging_flush(paging_get_kernel_pml4_phys());

    cpu_enable_smep_smap();

    register_interrupt_handler(14, &page_fault_handler);

    s_zero_frame = pmm_alloc_frame();
    s_sink_frame = s_zero_frame ? pmm_alloc_frame() : 0;
    if (s_sink_frame) {
        memset(P2V(s_zero_frame), 0, FRAME_SIZE);
        pmm_pin(s_zero_frame);
        pmm_pin(s_sink_frame);
    }

    terminal_writestring("[ok] Paging initialized (x86-64 long mode 4-level paging active, NX/SMEP/SMAP ready)\n");
}

uint64_t paging_get_kernel_pml4_phys(void) {
    return (uint64_t)&boot_pml4;
}

uint64_t* paging_get_kernel_pml4_virt(void) {
    return (uint64_t*) P2V(&boot_pml4);
}
