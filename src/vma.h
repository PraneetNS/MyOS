#ifndef _VMA_H
#define _VMA_H

#include <stdint.h>
#include <stddef.h>

#define VMA_PROT_READ    0x1
#define VMA_PROT_WRITE   0x2
#define VMA_PROT_EXEC    0x4

#define VMA_FLAG_ANON    0x01
#define VMA_FLAG_FILE    0x02
#define VMA_FLAG_STACK   0x04
#define VMA_FLAG_HEAP    0x08
#define VMA_FLAG_DEVICE  0x10
#define VMA_FLAG_SHARED  0x20
#define VMA_FLAG_GOING   0x80    /* is being unmapped */
#define VMA_FLAG_NOWRITE 0x100   /* shared, and the file was not open for writing: never writable */
#define VMA_FLAG_VDSO    0x40    /* the clock and the library of src/vdso; the same frames for all, never writable */

struct vnode;
struct process;

typedef struct vma {
    uint64_t start;       /* Inclusive, page-aligned virtual address */
    uint64_t end;         /* Exclusive, page-aligned virtual address */
    uint32_t prot;        /* VMA_PROT_* */
    uint32_t flags;       /* VMA_FLAG_* */
    struct vnode* file;   /* Backing vnode (or NULL) */
    uint64_t offset;      /* Offset in file */
    uint64_t file_size;   /* Size of file data in segment */
    uint64_t file_id;     /* Same nonzero value: same file with the same contents (vma_identify_file) */
    char file_path[256];  /* Canonical backing path for sandbox CAP_EXEC checks */
    struct vma* next;
} vma_t;

vma_t* vma_create(uint64_t start, uint64_t end, uint32_t prot, uint32_t flags,
                  struct vnode* file, uint64_t offset, uint64_t file_size);
void vma_set_file_path(vma_t* vma, const char* path);
int vma_insert(vma_t** list_head, vma_t* vma);
/* The rules for these are at vma_head() in vma.c. vma_find() is for callers with interrupts off. */
vma_t* vma_head(struct process* proc);
vma_t* vma_find(struct process* proc, uint64_t addr);
int vma_get(struct process* proc, uint64_t addr, vma_t* copy);  /* 1: found; the caller lets go of copy->file */
int vma_rights(struct process* proc, uint64_t addr, uint32_t* prot, uint64_t* end);
void vma_grow_stack(struct process* proc, uint64_t addr);
void vma_set_heap_end(struct process* proc, uint64_t end);
vma_t* vma_clone_of(struct process* proc);
int vma_add(struct process* proc, vma_t* vma);
vma_t* vma_clone_list(vma_t* head);
void vma_free_list(vma_t* head);
/* Read-only pages of a program can be shared between the processes that run it (CONFIG_SHARE_FILE_PAGES) */
void vma_identify_file(vma_t* vma);
int vma_share_file_page(struct process* proc, const vma_t* vma, uint64_t page_va); /* 0: mapped */
void vma_file_changed(uint32_t inode);
int vma_maps_cache(const vma_t* v);
int vma_overlaps(struct process* proc, uint64_t start, uint64_t end);
uint64_t vma_find_free_gap(struct process* proc, uint64_t len);
uint64_t vma_find_free_gap_in(vma_t* list, uint64_t aslr_offset, uint64_t len);
int vma_unmap_range(struct process* proc, uint64_t start, uint64_t len);
int vma_mprotect(struct process* proc, uint64_t start, uint64_t len, int prot);

#endif
