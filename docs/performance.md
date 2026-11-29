# MyOS Performance & Execve Cost Analysis

## 1. Executive Summary & Overview
This document details the micro-architectural execution cost breakdown of the `execve` system call and subsequent demand-paging runtime in MyOS. The measurements compare a lightweight utility binary (`hello.elf`, 85.6 KB) against a large multi-call binary (`busybox.elf`, 1.22 MB) on the x86-64 higher-half architecture.

All metrics were captured directly via hardware cycle counting (`rdtsc`) in the kernel across four distinct phases:
1. **Path Lookup**: Resolution of the executable path via `vfs_resolve_path_ex()` and canonical path normalization.
2. **File Read**: Reading the ELF binary image into memory through the VFS and FAT16 buffer cache (`bcache`), including ATA PIO sector transfer latency on cache misses.
3. **ELF Mapping**: Allocation of a new PML4 address space (`vmm_create_address_space()`), parsing of ELF64 program headers (`PT_LOAD`), creation of file-backed VMAs, initial user stack frame mapping, and ASLR randomization.
4. **Demand Page Faults**: Servicing `#PF` exceptions when the running binary touches mapped text, data, bss, and stack pages during execution until exit.

---

## 2. Exec Cost Breakdown Measurements

### 2.1 Raw Measurement Data

| Metric / Phase | `hello.elf` (Small Binary) | `busybox.elf` (1.2 MB Binary) |
| :--- | :---: | :---: |
| **Binary Size** | 85,592 bytes (~84 KB) | 1,218,368 bytes (~1.2 MB) |
| **1. Path Lookup** | 7,515,040 cycles (2.42%) | 3,558,111 cycles (0.21%) |
| **2. File Read** | 109,490,976 cycles (35.32%) | 1,457,977,280 cycles (88.06%) |
| ↳ *bcache hits* | 40 hits | 590 hits |
| ↳ *bcache misses (ATA PIO reads)* | 169 misses (169 sectors / 84.5 KB) | 2,384 misses (2,384 sectors / 1.19 MB) |
| **3. ELF Mapping** | 192,983,072 cycles (62.25%) | 194,214,240 cycles (11.73%) |
| **Total `execve` System Call Cost** | **309,989,088 cycles** | **1,655,749,631 cycles** |
| **4. Demand Page Faults** | 6 faults, 21,973,952 cycles | 22 faults, 141,540,320 cycles |
| ↳ *Mean cycles per page fault* | ~3,662,325 cycles | ~6,433,650 cycles |
| ↳ *bcache hits during page faults* | 110 hits | 4,694 hits |
| ↳ *bcache misses during page faults*| 24 misses (24 ATA sectors) | 154 misses (154 ATA sectors) |

---

## 3. Detailed Phase Breakdown & Analysis

### 3.1 Path Lookup
- Traverses the directory hierarchy using `vfs_resolve_path_ex()`, evaluating path separators, checking permissions (`agent_check_access`), and resolving relative components (`.` and `..`).
- **Cost**: 3.5M–7.5M cycles. For short paths in root (`/bin/hello.elf` or `/bin/busybox.elf`), lookup cost is negligible (<3% of total execve).

### 3.2 File Read (ATA PIO & Buffer Cache)
- In the baseline `execve` implementation, the kernel allocates a temporary kernel buffer and reads the entire binary image from disk before parsing:
  - For `hello.elf` (85.6 KB): 169 ATA 512-byte sectors transferred via PIO (`inw(0x1F0)`), incurring ~109.5M cycles.
  - For `busybox.elf` (1.22 MB): 2,384 ATA 512-byte sectors transferred via PIO, incurring **1,458,000,000 cycles** (accounting for **88.06%** of the entire execve latency).
- The 64-block buffer cache (`BCACHE_NUM_BLOCKS = 64`) provides caching for metadata and recent cluster directory tables, but cannot hold a 1.2 MB binary. Consequently, large binaries experience near 100% cache eviction, forcing continuous synchronous ATA disk I/O.

### 3.3 ELF Mapping
- Involves:
  - Allocating a new page directory hierarchy (`vmm_create_address_space()`).
  - Iterating over ELF `PT_LOAD` segments, computing canonical segment boundaries, and inserting `vma_t` entries into the process's sorted VMA list (`VMA_FLAG_FILE`).
  - Mapping the initial top user stack page and populating argument/environment vectors (`argc`, `argv`, `envp`, `auxv`).
  - Generating CSPRNG entropy for ASLR slides.
- **Cost**: Constant-time overhead of ~193M–194M cycles regardless of binary size, dominated by address space page allocation and initial stack page frame mapping.

### 3.4 Runtime Demand Page Faults
- Once userspace execution begins, text and data pages are brought in on demand by `page_fault_handler`:
  - `hello.elf`: Experienced 6 demand page faults (4 text/rodata pages, 1 data page, 1 stack page) before exiting, consuming 22M cycles.
  - `busybox.elf`: Executing a basic applet (`busybox true`) touched 22 distinct 4KB pages across text, GOT/data, and stack, consuming 141.5M cycles.
  - Because `bcache` holds frequently accessed sectors in RAM, page fault servicing achieved a high hit rate (4,694 hits vs 154 misses in `busybox`), keeping mean fault latency to ~6.4M cycles.

---

## 4. Key Architectural Insights for Planned Page Cache
1. **Elimination of Eager File Reads**:
   - Currently, `sys_execve()` eagerly reads the entire binary into a kernel buffer to parse headers, which accounts for **88.1% of the execution time** for 1.2MB binaries.
   - With a Page Cache, `execve` will read **only the first 4KB page** (containing the ELF header and program headers), create the file-backed VMAs, and immediately return. This will reduce `busybox` execve latency from **1,655M cycles to ~200M cycles**—an immediate **88% reduction in process startup time**.
2. **Page Cache Frame Sharing**:
   - Multiple instances of `busybox` or multi-agent workers currently re-read identical code segments from disk. A page-aligned physical frame cache indexed by `(vnode, page_index)` will allow concurrent processes to share the same physical text frames read-only, saving megabytes of RAM and eliminating redundant ATA PIO transfers.
3. **Cluster-Sized Read-Ahead**:
   - Pairing the page cache with a 4-page (16KB) or 8-page (32KB) read-ahead on sequential demand faults will amortize the per-sector ATA command overhead.
