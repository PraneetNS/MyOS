#ifndef ELF_H
#define ELF_H

#include <stdint.h>
#include <stddef.h>
#include "vmm.h"
#include "vma.h"

struct vnode;
struct process;

/* Validate an ELF64 x86-64 image header and program headers, and extract
   PT_INTERP path if present.
   Returns:
     1 if valid ELF64 with PT_INTERP (path written to interp_out)
     0 if valid static ELF64 (no PT_INTERP)
    <0 negative errno (-ENOEXEC) if invalid/malformed */
int elf_inspect_image(const uint8_t* image, uint64_t image_size, uint64_t file_size,
                      int allow_interp, char* interp_out, size_t interp_max);

/* Full ELF64 loader supporting static ET_EXEC, static-PIE ET_DYN, and
   dynamically-linked PT_INTERP executables. */
int elf_load_into_ex(const uint8_t* image, uint64_t image_size, uint64_t file_size,
                     struct vnode* vn, const char* main_path,
                     const uint8_t* interp_image, uint64_t interp_size, uint64_t interp_file_size,
                     struct vnode* interp_vn, const char* interp_path,
                     struct process* proc, address_space_t* as,
                     int argc, const char* const* argv,
                     int envc, const char* const* envp,
                     uint64_t* out_entry, uint64_t* out_stack_top,
                     vma_t** out_vmas);

/* Convenience wrapper for static ELF loading (used by process_spawn_from_elf) */
int elf_load_into(const uint8_t* image, uint64_t image_size,
                  struct vnode* vn, struct process* proc,
                  address_space_t* as, int argc, const char* const* argv,
                  int envc, const char* const* envp,
                  uint64_t* out_entry, uint64_t* out_stack_top,
                  vma_t** out_vmas);

#endif
