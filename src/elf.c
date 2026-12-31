#include "elf.h"
#include "clock.h"
#include "vmm.h"
#include "paging.h"
#include "process.h"
#include "io.h"
#include "serial.h"
#include "kheap.h"
#include "errno.h"

#define EI_NIDENT 16

typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed)) Elf64_Phdr;

#define PT_LOAD      1
#define PT_DYNAMIC   2
#define PT_INTERP    3
#define PT_NOTE      4
#define PT_SHLIB     5
#define PT_PHDR      6
#define PT_TLS       7
#define PT_GNU_STACK 0x6474e551
#define PT_GNU_RELRO 0x6474e552

#define EM_X86_64   62
#define ET_EXEC      2
#define ET_DYN       3

#define PAGE_SIZE 4096ULL
#define ELF_MAX_PHNUM CONFIG_ELF_PHNUM
#define ELF_MAX_SEG_MEMSZ (512ULL * 1024ULL * 1024ULL)
#define ELF_USER_VA_LIMIT 0x00007FFFF0000000ULL

extern uint32_t random_u32(void);

struct auxv_pair {
    uint64_t type;
    uint64_t val;
};

int elf_inspect_image(const uint8_t* image, uint64_t image_size, uint64_t file_size,
                      int allow_interp, char* interp_out, size_t interp_max) {
    if (interp_out && interp_max > 0) interp_out[0] = '\0';
    if (!image || image_size < sizeof(Elf64_Ehdr) || file_size < image_size) {
        return -ENOEXEC;
    }

    const Elf64_Ehdr* eh = (const Elf64_Ehdr*) image;

    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F') {
        return -ENOEXEC;
    }
    if (eh->e_ident[4] != 2 || eh->e_ident[5] != 1) {
        return -ENOEXEC; /* Must be ELF64 little-endian */
    }
    if (eh->e_machine != EM_X86_64) {
        return -ENOEXEC;
    }
    if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
        return -ENOEXEC;
    }
    if (eh->e_ehsize < sizeof(Elf64_Ehdr)) {
        return -ENOEXEC;
    }
    if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0 || eh->e_phnum > ELF_MAX_PHNUM) {
        return -ENOEXEC;
    }
    uint64_t ph_table_size = (uint64_t)eh->e_phnum * (uint64_t)eh->e_phentsize;
    if (eh->e_phoff > image_size || ph_table_size > image_size - eh->e_phoff) {
        return -ENOEXEC;
    }

    const Elf64_Phdr* phdrs = (const Elf64_Phdr*)(image + eh->e_phoff);

    uint64_t load_starts[ELF_MAX_PHNUM];
    uint64_t load_ends[ELF_MAX_PHNUM];
    int load_count = 0;
    int has_interp = 0;

    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr* ph = &phdrs[i];

        if (ph->p_type == PT_INTERP) {
            if (!allow_interp || has_interp) {
                return -ENOEXEC; /* Nested/self/duplicate PT_INTERP forbidden */
            }
            if (ph->p_filesz < 2 || ph->p_filesz >= 256) {
                return -ENOEXEC;
            }
            if (ph->p_offset > image_size || ph->p_filesz > image_size - ph->p_offset) {
                return -ENOEXEC;
            }
            const char* raw = (const char*)(image + ph->p_offset);
            /* Must be NUL-terminated within p_filesz and start with '/' */
            size_t slen = 0;
            int found_nul = 0;
            for (uint64_t k = 0; k < ph->p_filesz; k++) {
                if (raw[k] == '\0') { found_nul = 1; break; }
                slen++;
            }
            if (!found_nul || slen == 0 || raw[0] != '/') {
                return -ENOEXEC;
            }
            if (interp_out && interp_max > 0) {
                if (slen >= interp_max) return -ENOEXEC;
                for (size_t k = 0; k <= slen; k++) interp_out[k] = raw[k];
            }
            has_interp = 1;
            continue;
        }

        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_memsz == 0) continue;

        /* Validate sizes and overflow against full file_size */
        if (ph->p_filesz > ph->p_memsz) return -ENOEXEC;
        if (ph->p_memsz > ELF_MAX_SEG_MEMSZ) return -ENOEXEC;
        if (ph->p_offset > file_size || ph->p_filesz > file_size - ph->p_offset) {
            return -ENOEXEC;
        }
        if (ph->p_vaddr >= ELF_USER_VA_LIMIT || ph->p_memsz > ELF_USER_VA_LIMIT - ph->p_vaddr) {
            return -ENOEXEC;
        }
        if (ph->p_align > 1 && ((ph->p_vaddr & (PAGE_SIZE - 1)) != (ph->p_offset & (PAGE_SIZE - 1)))) {
            /* Only enforce page congruence when align >= PAGE_SIZE */
            if (ph->p_align >= PAGE_SIZE) {
                return -ENOEXEC;
            }
        }

        /* Check raw virtual range overlap against prior PT_LOADs */
        uint64_t cur_s = ph->p_vaddr;
        uint64_t cur_e = ph->p_vaddr + ph->p_memsz;
        for (int j = 0; j < load_count; j++) {
            if (cur_s < load_ends[j] && load_starts[j] < cur_e) {
                return -ENOEXEC; /* Overlapping PT_LOAD segments */
            }
        }
        load_starts[load_count] = cur_s;
        load_ends[load_count] = cur_e;
        load_count++;
    }

    if (load_count == 0) {
        return -ENOEXEC;
    }

    return has_interp ? 1 : 0;
}

static int map_elf_segments(const Elf64_Ehdr* eh, const uint8_t* image,
                            uint64_t load_base, struct vnode* vn, const char* file_path,
                            vma_t** vmas_head, uint64_t* out_phdr_va) {
    const Elf64_Phdr* phdrs = (const Elf64_Phdr*)(image + eh->e_phoff);
    uint64_t phdr_va = 0;

    for (int i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_PHDR) {
            phdr_va = load_base + phdrs[i].p_vaddr;
        }
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (phdrs[i].p_memsz == 0) continue;

        if (phdr_va == 0 && eh->e_phoff >= phdrs[i].p_offset &&
            eh->e_phoff < phdrs[i].p_offset + phdrs[i].p_filesz) {
            phdr_va = load_base + phdrs[i].p_vaddr + (eh->e_phoff - phdrs[i].p_offset);
        }

        uint64_t vaddr = load_base + phdrs[i].p_vaddr;
        if (vaddr < load_base || vaddr >= ELF_USER_VA_LIMIT ||
            phdrs[i].p_memsz > ELF_USER_VA_LIMIT - vaddr) {
            return -ENOEXEC;
        }

        uint64_t page_off  = vaddr & (PAGE_SIZE - 1);
        uint64_t seg_start = vaddr & ~(PAGE_SIZE - 1);
        uint64_t seg_end   = (vaddr + phdrs[i].p_memsz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (seg_end <= seg_start || seg_end > ELF_USER_VA_LIMIT) {
            return -ENOEXEC;
        }
        uint64_t file_off  = (phdrs[i].p_offset >= page_off) ? (phdrs[i].p_offset - page_off) : 0;
        uint64_t file_sz   = (phdrs[i].p_filesz > 0) ? (phdrs[i].p_filesz + page_off) : 0;

        uint32_t prot = 0;
        if (phdrs[i].p_flags & 4) prot |= VMA_PROT_READ;
        if (phdrs[i].p_flags & 2) prot |= VMA_PROT_WRITE;
        if (phdrs[i].p_flags & 1) prot |= VMA_PROT_EXEC;

        /* Handle adjacent PT_LOAD segments that share a 4KB boundary page (same file) */
        vma_t* existing = *vmas_head;
        vma_t* overlap = NULL;
        while (existing) {
            if (!(seg_end <= existing->start || seg_start >= existing->end)) {
                overlap = existing;
                break;
            }
            existing = existing->next;
        }
        if (overlap) {
            /* Only allow boundary-page sharing within the same backing file */
            if (overlap->file != vn) {
                return -ENOEXEC;
            }
            if (overlap->start == seg_start) {
                if (seg_end > overlap->end) overlap->end = seg_end;
                overlap->prot |= prot;
                if (file_sz > overlap->file_size) overlap->file_size = file_sz;
                continue;
            } else if (overlap->end == seg_start + PAGE_SIZE && overlap->start < seg_start) {
                overlap->end = seg_start;
                if (overlap->file_size > (overlap->end - overlap->start)) {
                    overlap->file_size = overlap->end - overlap->start;
                }
                prot |= overlap->prot;
            } else {
                return -ENOEXEC;
            }
        }

        vma_t* vma = vma_create(seg_start, seg_end, prot, VMA_FLAG_FILE, vn, file_off, file_sz);
        if (!vma) return -ENOMEM;
        vma_set_file_path(vma, file_path);
#if CONFIG_SHARE_FILE_PAGES
        vma_identify_file(vma);
#endif
        if (vma_insert(vmas_head, vma) != 0) {
            if (vma->file) vnode_unref(vma->file);
            kfree(vma);
            return -ENOEXEC;
        }
    }

    if (out_phdr_va) {
        *out_phdr_va = (phdr_va != 0) ? phdr_va : (load_base + eh->e_phoff);
    }
    return 0;
}

int elf_load_into_ex(const uint8_t* image, uint64_t image_size, uint64_t file_size,
                     struct vnode* vn, const char* main_path,
                     const uint8_t* interp_image, uint64_t interp_size, uint64_t interp_file_size,
                     struct vnode* interp_vn, const char* interp_path,
                     struct process* proc, address_space_t* as,
                     int argc, const char* const* argv,
                     int envc, const char* const* envp,
                     uint64_t* out_entry, uint64_t* out_stack_top,
                     vma_t** out_vmas) {
    if (out_vmas) *out_vmas = NULL;
    vma_t* vmas = NULL;

    int inspect_r = elf_inspect_image(image, image_size, file_size, 1, NULL, 0);
    if (inspect_r < 0) {
        serial_printf("[elf] rejected invalid main ELF image (%d)\n", inspect_r);
        return -1;
    }
    if (inspect_r == 1 && (!interp_image || !interp_vn)) {
        serial_printf("[elf] PT_INTERP binary requires interpreter image\n");
        return -1;
    }

    const Elf64_Ehdr* eh = (const Elf64_Ehdr*) image;

    /* Validate interpreter if provided (must NOT have PT_INTERP itself) */
    const Elf64_Ehdr* interp_eh = NULL;
    if (interp_image) {
        int ires = elf_inspect_image(interp_image, interp_size, interp_file_size, 0, NULL, 0);
        if (ires != 0) {
            serial_printf("[elf] rejected invalid PT_INTERP interpreter image (%d)\n", ires);
            return -1;
        }
        interp_eh = (const Elf64_Ehdr*) interp_image;
    }

    uint64_t load_base = 0;
    if (eh->e_type == ET_DYN) {
        load_base = 0x0000555555550000ULL + (proc ? proc->aslr_pie_offset : 0);
    }

    uint64_t interp_base = 0;
    if (interp_eh) {
        if (interp_eh->e_type == ET_DYN) {
            interp_base = 0x00007F2000000000ULL + (((uint64_t)(random_u32() & 0xFFFFULL)) << 12);
        } else {
            interp_base = 0;
        }
    }

    serial_printf("[elf] valid ELF64/x86-64 binary, type=%s, entry=0x%lx%s%s\n",
                  eh->e_type == ET_DYN ? "ET_DYN(PIE)" : "ET_EXEC",
                  (unsigned long)(load_base + eh->e_entry),
                  interp_eh ? ", interp=" : "",
                  interp_eh ? (interp_path ? interp_path : "<interp>") : "");

    uint64_t phdr_va = 0;
    if (map_elf_segments(eh, image, load_base, vn, main_path, &vmas, &phdr_va) != 0) {
        vma_free_list(vmas);
        return -1;
    }

    if (interp_eh) {
        if (map_elf_segments(interp_eh, interp_image, interp_base, interp_vn, interp_path, &vmas, NULL) != 0) {
            vma_free_list(vmas);
            return -1;
        }
    }

    /* Create heap VMA (starts at HEAP_BASE + aslr_brk_offset, initially 0 bytes) */
    uint64_t heap_start = HEAP_BASE + (proc ? proc->aslr_brk_offset : 0);
    vma_t* heap_vma = vma_create(heap_start, heap_start, VMA_PROT_READ | VMA_PROT_WRITE,
                                 VMA_FLAG_ANON | VMA_FLAG_HEAP, NULL, 0, 0);
    if (heap_vma) {
        if (vma_insert(&vmas, heap_vma) != 0) {
            kfree(heap_vma);
        }
    }

    /* Create stack VMA: starts with initial top page, auto-grows downward on fault */
    uint64_t stack_top_max = USER_STACK_TOP - (proc ? proc->aslr_stack_offset : 0);
    stack_top_max &= ~15ULL; /* 16-byte alignment */

    uint64_t top_page_vaddr = (stack_top_max - 1) & ~(PAGE_SIZE - 1);
    vma_t* stack_vma = vma_create(top_page_vaddr, USER_STACK_TOP, VMA_PROT_READ | VMA_PROT_WRITE,
                                  VMA_FLAG_ANON | VMA_FLAG_STACK, NULL, 0, 0);
    if (!stack_vma || vma_insert(&vmas, stack_vma) != 0) {
        if (stack_vma) kfree(stack_vma);
        vma_free_list(vmas);
        return -1;
    }

#if CONFIG_VDSO
    /* The clock and the library that reads it, at the top of the area for mappings, which begins at a random place.
     * The pages get there when they are used. */
    uint64_t vdso_va = 0;
    if (proc) {
        uint64_t at = vma_find_free_gap_in(vmas, proc->aslr_mmap_offset, VDSO_SIZE);
        vma_t* clock_vma = at ? vma_create(at, at + 4096, VMA_PROT_READ, VMA_FLAG_VDSO, NULL, 0, 0) : NULL;
        vma_t* code_vma = at ? vma_create(at + 4096, at + 8192, VMA_PROT_READ | VMA_PROT_EXEC, VMA_FLAG_VDSO, NULL, 4096, 0) : NULL;
        if (clock_vma && code_vma) {
            vma_insert(&vmas, clock_vma);
            vma_insert(&vmas, code_vma);
            vdso_va = at + 4096;
        } else {
            if (clock_vma) kfree(clock_vma);
            if (code_vma) kfree(code_vma);
        }
    }
#endif

    /* Map initial top stack page (and one page below if args+env need >2KB) */
    uint64_t top_frame_phys = vmm_map_user_page(as, top_page_vaddr);
    if (!top_frame_phys) {
        serial_printf("[elf] failed to map user stack\n");
        vma_free_list(vmas);
        return -1;
    }


    if (argc < 0 || !argv) argc = 0;
    if (argc > 1024) argc = 1024;
    if (envc < 0 || !envp) envc = 0;
    if (envc > 128) envc = 128;

    uint64_t* str_vaddrs = (uint64_t*) kmalloc((size_t)(argc > 0 ? argc : 1) * sizeof(uint64_t));
    uint64_t* env_vaddrs = (uint64_t*) kmalloc((size_t)(envc > 0 ? envc : 1) * sizeof(uint64_t));
    if (!str_vaddrs || !env_vaddrs) {
        if (str_vaddrs) kfree(str_vaddrs);
        if (env_vaddrs) kfree(env_vaddrs);
        vma_free_list(vmas);
        return -1;
    }
    uint8_t* page_ptr = (uint8_t*) P2V(top_frame_phys);
    uint64_t cur_sp = stack_top_max;

    /* Ensure all strings + pointers fit in the initial mapped stack pages */
    uint64_t needed_bytes = 16 + 256 + (uint64_t)(argc + envc + 40) * 8ULL;
    const char* exec_name = (argc > 0 && argv[0]) ? argv[0] : "myos";
    uint64_t exec_len = 0;
    while (exec_name[exec_len]) exec_len++;
    exec_len++;
    needed_bytes += exec_len;
    for (int i = 0; i < envc; i++) {
        const char* s = envp[i] ? envp[i] : "";
        uint64_t l = 0; while (s[l]) l++;
        needed_bytes += l + 1;
    }
    for (int i = 0; i < argc; i++) {
        const char* s = argv[i] ? argv[i] : "";
        uint64_t l = 0; while (s[l]) l++;
        needed_bytes += l + 1;
    }
    if (needed_bytes > (stack_top_max - top_page_vaddr)) {
        /* Map up to 32 additional pages (128 KB) below top_page_vaddr for large argv/envp */
        uint64_t extra_pages = (needed_bytes - (stack_top_max - top_page_vaddr) + PAGE_SIZE - 1) / PAGE_SIZE;
        if (extra_pages > 32) {
            kfree(str_vaddrs);
            kfree(env_vaddrs);
            vma_free_list(vmas);
            return -1;
        }
        for (uint64_t ep = 1; ep <= extra_pages; ep++) {
            uint64_t va = top_page_vaddr - ep * PAGE_SIZE;
            if (!vmm_map_user_page(as, va)) {
                kfree(str_vaddrs);
                kfree(env_vaddrs);
                vma_free_list(vmas);
                return -1;
            }
            stack_vma->start = va;
        }
    }

    /* Helper lambda-style write to user stack across mapped pages */
    #define STACK_WRITE_BYTES(dst_va, src_ptr, count) do { \
        uint64_t _va = (dst_va); \
        const uint8_t* _sp = (const uint8_t*)(src_ptr); \
        uint64_t _rem = (count); \
        while (_rem > 0) { \
            uint64_t _pva = _va & ~(PAGE_SIZE - 1); \
            uint64_t _off = _va & (PAGE_SIZE - 1); \
            uint64_t _chunk = PAGE_SIZE - _off; \
            if (_chunk > _rem) _chunk = _rem; \
            uint64_t _pa = (_pva == top_page_vaddr) ? top_frame_phys : vmm_virt_to_phys(as, _pva); \
            uint8_t* _dp = (uint8_t*) P2V(_pa) + _off; \
            for (uint64_t _k = 0; _k < _chunk; _k++) _dp[_k] = _sp[_k]; \
            _va += _chunk; _sp += _chunk; _rem -= _chunk; \
        } \
    } while (0)
    #define STACK_WRITE_U64(dst_va, val64) do { \
        uint64_t _v64 = (val64); \
        STACK_WRITE_BYTES((dst_va), &_v64, 8); \
    } while (0)

    (void)page_ptr;

    /* 1. 16-byte random bytes for AT_RANDOM */
    cur_sp -= 16;
    uint64_t at_random_va = cur_sp;
    uint32_t rand_words[4];
    for (int k = 0; k < 4; k++) rand_words[k] = random_u32();
    STACK_WRITE_BYTES(at_random_va, rand_words, 16);

    /* 2. Push execfn (argv[0] or binary name) */
    cur_sp -= exec_len;
    uint64_t execfn_va = cur_sp;
    STACK_WRITE_BYTES(execfn_va, exec_name, exec_len);

    /* 3. Push envp strings */
    for (int i = envc - 1; i >= 0; i--) {
        const char* s = envp[i] ? envp[i] : "";
        uint64_t len = 0;
        while (s[len]) len++;
        len++;
        cur_sp -= len;
        env_vaddrs[i] = cur_sp;
        STACK_WRITE_BYTES(cur_sp, s, len);
    }

    /* 4. Push argv strings */
    for (int i = argc - 1; i >= 0; i--) {
        const char* s = argv[i] ? argv[i] : "";
        uint64_t len = 0;
        while (s[len]) len++;
        len++;
        cur_sp -= len;
        str_vaddrs[i] = cur_sp;
        STACK_WRITE_BYTES(cur_sp, s, len);
    }

    /* 8-byte align string bottom */
    cur_sp &= ~7ULL;

    /* 5. Prepare AUXV entries */
    uint64_t is_secure = (proc && proc->agent_id > 0) ? 1ULL : 0ULL;
    struct auxv_pair auxv[17];
    int n_auxv = 0;
    auxv[n_auxv++] = (struct auxv_pair){ 31 /* AT_EXECFN */, execfn_va };
    auxv[n_auxv++] = (struct auxv_pair){ 25 /* AT_RANDOM */, at_random_va };
#if CONFIG_VDSO
    if (vdso_va) auxv[n_auxv++] = (struct auxv_pair){ 33 /* AT_SYSINFO_EHDR */, vdso_va };
#endif
    auxv[n_auxv++] = (struct auxv_pair){ 23 /* AT_SECURE */, is_secure };
    auxv[n_auxv++] = (struct auxv_pair){ 17 /* AT_CLKTCK */, 100 };
    auxv[n_auxv++] = (struct auxv_pair){ 14 /* AT_EGID */,   0 };
    auxv[n_auxv++] = (struct auxv_pair){ 13 /* AT_GID */,    0 };
    auxv[n_auxv++] = (struct auxv_pair){ 12 /* AT_EUID */,   0 };
    auxv[n_auxv++] = (struct auxv_pair){ 11 /* AT_UID */,    0 };
    auxv[n_auxv++] = (struct auxv_pair){ 9  /* AT_ENTRY */,  load_base + eh->e_entry };
    auxv[n_auxv++] = (struct auxv_pair){ 8  /* AT_FLAGS */,  0 };
    auxv[n_auxv++] = (struct auxv_pair){ 7  /* AT_BASE */,   interp_eh ? interp_base : 0ULL };
    auxv[n_auxv++] = (struct auxv_pair){ 6  /* AT_PAGESZ */, PAGE_SIZE };
    auxv[n_auxv++] = (struct auxv_pair){ 5  /* AT_PHNUM */,  eh->e_phnum };
    auxv[n_auxv++] = (struct auxv_pair){ 4  /* AT_PHENT */,  eh->e_phentsize };
    auxv[n_auxv++] = (struct auxv_pair){ 3  /* AT_PHDR */,   phdr_va };
    auxv[n_auxv++] = (struct auxv_pair){ 0  /* AT_NULL */,   0 };

    uint64_t total_quads = 1 + (uint64_t)argc + 1 + (uint64_t)envc + 1 + (2ULL * (uint64_t)n_auxv);
    if ((cur_sp - total_quads * 8ULL) % 16ULL != 0) {
        cur_sp -= 8; /* 16-byte align final rsp */
    }

    for (int i = n_auxv - 1; i >= 0; i--) {
        cur_sp -= 8;
        STACK_WRITE_U64(cur_sp, auxv[i].val);
        cur_sp -= 8;
        STACK_WRITE_U64(cur_sp, auxv[i].type);
    }

    cur_sp -= 8;
    STACK_WRITE_U64(cur_sp, 0ULL);

    for (int i = envc - 1; i >= 0; i--) {
        cur_sp -= 8;
        STACK_WRITE_U64(cur_sp, env_vaddrs[i]);
    }

    cur_sp -= 8;
    STACK_WRITE_U64(cur_sp, 0ULL);

    for (int i = argc - 1; i >= 0; i--) {
        cur_sp -= 8;
        STACK_WRITE_U64(cur_sp, str_vaddrs[i]);
    }

    cur_sp -= 8;
    STACK_WRITE_U64(cur_sp, (uint64_t) argc);

    #undef STACK_WRITE_U64
    #undef STACK_WRITE_BYTES

    kfree(str_vaddrs);
    kfree(env_vaddrs);

    *out_entry = interp_eh ? (interp_base + interp_eh->e_entry) : (load_base + eh->e_entry);
    *out_stack_top = cur_sp;
    if (out_vmas) *out_vmas = vmas;
    return 0;
}

int elf_load_into(const uint8_t* image, uint64_t image_size,
                  struct vnode* vn, struct process* proc,
                  address_space_t* as, int argc, const char* const* argv,
                  int envc, const char* const* envp,
                  uint64_t* out_entry, uint64_t* out_stack_top,
                  vma_t** out_vmas) {
    return elf_load_into_ex(image, image_size, image_size, vn, proc ? proc->exe_path : NULL,
                            NULL, 0, 0, NULL, NULL,
                            proc, as, argc, argv, envc, envp,
                            out_entry, out_stack_top, out_vmas);
}
