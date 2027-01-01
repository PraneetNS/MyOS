# Memory management

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

The normal kernel. [The small build](tiny.md) has other limits, all in `src/config.h`.

## Address space

48-bit addresses, 4-level page tables, 4 KB pages for programs.

| Range | Use |
|:---|:---|
| `0x0000000000400000` | Programs with a fixed address. Page 0 is never mapped, so a NULL pointer faults |
| `0x0000000010000000` and up | Heap of the program (`brk`), at most 2 GB, start moved by up to 512 MB |
| `0x0000555555550000` and up | Position-independent programs, moved by up to 1 GB |
| `0x0000700000000000` to `0x00007F0000000000` | `mmap`, from the top down, start moved by up to 512 MB. First come two pages of the kernel: the clock and the library that reads it (`src/vdso`), the same frames in all programs and never writable |
| up to `0x00007FFFFFFFE000` | Stack, moved by up to 8 MB |
| `0xFFFF800000000000` and up | All physical memory, for the kernel. `P2V()` and `V2P()` convert |
| `0xFFFFFFFF80100000` and up | The kernel itself. Its address is not random |
| `0xFFFFFFFFA0000000` to `0xFFFFFFFFB0000000` | Device memory (`src/ioremap.c`) |
| `0xFFFFFFFFB0000000` and up | Kernel stacks, 128 KB apart, with an unmapped page below each (`src/kstack.c`) |

The CPU must support 1 GB pages, which map the physical memory.

## Physical memory

`src/pmm.c` has one bit per 4 KB frame, for up to 16 GB. RAM above that is not used. Two tables, sized at boot, hold for each frame:

- **How many mappings use it** (16 bits). The frame is free again when this reaches 0. A count that reaches its maximum stays there.
- **Which agent pays for it**, until the last user is gone.

The last 8 frames are kept back so that the kernel can end a process when nothing else is left. There is no swap.

**The cache for the disk** (`src/bcache.c`) starts with 2 MB (1 MB below 96 MB of RAM). While more than an eighth of the RAM is free it takes more, up to a quarter of the RAM, from the upper end.
When frames get short, `pmm.c` takes them back, those that were not used for the longest time first. That works at any moment, except for blocks that
still have to be written; of those there are at most 2 MB. `/proc/meminfo` shows what can be taken back as `Cached` and counts it in `MemFree`. A file larger than half of what the cache can have is not kept.

## Programs

Each process has a list of areas (`src/vma.c`): anonymous memory, file, stack, heap, shared memory or device. Nothing is allocated when an area is made. The first access faults, and `src/paging.c` then provides the page.

- **`fork`** shares all private pages read-only and copies a page when one side writes to it.
- **File mappings** are read page by page. `MAP_PRIVATE` works on every file system. `MAP_SHARED` with writing works on tmpfs and MyFS; on FAT it is read-only, and writing fails with `ENODEV`. A shared mapping of a file that was not open for writing stays read-only, also after `mprotect`.
- **Files on tmpfs** and `MAP_SHARED | MAP_ANONYMOUS` share the same frames between processes. Touching a page behind the end of the file raises `SIGBUS`.
- **An agent's `max_mem_pages`** counts its pages, page tables and kernel stacks. `mmap` and `brk` fail with `ENOMEM` when it is used up.

When a page cannot be provided, the process that touched it ends. If that happens inside a system call, the kernel first finishes the call with a scratch page, so that no lock stays held.

## Kernel heap

`kmalloc` and `kfree` (`src/kheap.c`) take 256 KB pieces of contiguous frames and give them out first-fit. In the debug build, which is the default, each block has marks at both ends, freed memory is filled with a pattern, and an overflow or double free stops the kernel. The heap may not be used from interrupt handlers: the debug build stops, the release build returns NULL.

## CPU protection

- **NX**: data, heap and stack are not executable.
- **SMEP, SMAP**: the kernel cannot run user pages, and reads them only between `user_access_begin()` and `user_access_end()`.
- **W^X** for agents: no mapping may be writable and executable at the same time.

## Tests

Sessions 1, 5, 7, 16, 22, 25 and 28 of `tools/test_boot.sh`, `tools/test_kmalloc.py`, `tools/test_kstack.py` and `tools/test_mem_budget.sh`. Nine of the switched-off protections in `tools/mutation_check.sh` are about memory budgets.
