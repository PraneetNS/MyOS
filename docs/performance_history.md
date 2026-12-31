# Older measurements of program starts

> **Historical:** measurements from before v0.9.0, not repeated since. Today's numbers are in [performance.md](performance.md).

## 1. Executive Summary & Overview
This document details the micro-architectural execution cost breakdown of the `execve` system call and subsequent demand-paging runtime in MyOS. The measurements compare a lightweight utility binary (`hello.elf`, 85.6 KB) against a large multi-call binary (`busybox.elf`, 1.22 MB) on the x86-64 higher-half architecture across both QEMU TCG (emulation) and Linux KVM (`-enable-kvm`, hardware virtualization).

> [!NOTE] Measurement Methodology: TCG vs KVM
> `rdtsc` readings under **QEMU TCG** (Tiny Code Generator) do not measure real physical CPU cycles; rather, they reflect virtual cycles emulated by TCG translation blocks. In contrast, under **KVM** (`-enable-kvm`), `rdtsc` directly measures host hardware CPU clock cycles via hardware virtualization extensions (VT-x/SVM). Hardware I/O operations (such as ATA PIO `inw`/`outw`) under KVM cause VM-exits back to userspace QEMU, incurring real hypervisor intercept overhead.

All metrics are captured directly via hardware cycle counting (`rdtsc`) in the kernel across four distinct phases:
1. **Path Lookup**: Resolution of the executable path via `vfs_resolve_path_ex()` and canonical path normalization.
2. **File Read**: Reading the ELF binary image into memory through the VFS and FAT16 buffer cache (`bcache`), including ATA PIO sector transfer latency on cache misses.
3. **ELF Mapping**: Allocation of a new PML4 address space (`vmm_create_address_space()`), parsing of ELF64 program headers (`PT_LOAD`), creation of file-backed VMAs, initial user stack frame mapping, and ASLR randomization.
4. **Demand Page Faults**: Servicing `#PF` exceptions when the running binary touches mapped text, data, bss, and stack pages during execution until exit.

---

## 2. Exec Cost Breakdown Measurements

### 2.1 Comparative Measurement Data (TCG vs KVM)

| Metric / Phase | `hello.elf` (TCG) | `hello.elf` (KVM) | `busybox.elf` (TCG) | `busybox.elf` (KVM) |
| :--- | :---: | :---: | :---: | :---: |
| **Binary Size** | 85,592 bytes (~84 KB) | 85,592 bytes (~84 KB) | 1,218,368 bytes (~1.2 MB) | 1,218,368 bytes (~1.2 MB) |
| **1. Path Lookup** | 7,515,040 cycles | 55,578,784 cycles | 3,558,111 cycles | 19,744,448 cycles |
| **2. File Read** | 109,490,976 cycles | 1,117,545,024 cycles | 1,457,977,280 cycles | 15,875,118,080 cycles |
| ↳ *bcache hits* | 40 hits | 40 hits | 590 hits | 590 hits |
| ↳ *bcache misses (ATA PIO reads)* | 169 misses (84.5 KB) | 169 misses (84.5 KB) | 2,384 misses (1.19 MB) | 2,384 misses (1.19 MB) |
| **3. ELF Mapping (Optimized)** | **1,087,584 cycles** | **8,590,048 cycles** | **1,112,448 cycles** | **8,697,537 cycles** |
| ↳ *ELF Mapping (Prior to Fix)* | *192,983,072 cycles* | *—* | *194,214,240 cycles* | *—* |
| **Total `execve` System Call Cost** | **118,093,600 cycles** | **1,181,713,856 cycles** | **1,462,647,839 cycles** | **15,903,560,065 cycles** |
| **4. Demand Page Faults** | 6 faults, 21,973,952 cycles | 6 faults, 302,330,084 cycles | 22 faults, 141,540,320 cycles | 22 faults, 1,097,229,269 cycles |
| ↳ *Mean cycles per page fault* | ~3,662,325 cycles | ~50,388,347 cycles | ~6,433,650 cycles | ~49,874,057 cycles |
| ↳ *bcache hits during page faults* | 110 hits | 93 hits | 4,694 hits | 4,688 hits |
| ↳ *bcache misses during page faults*| 24 misses | 41 misses | 154 misses | 160 misses |

---

## 3. Profiling & Optimization of ELF Mapping in `execve`

### 3.1 Identification of the ~193M Cycle Bottleneck
Profiling of the unoptimized `execve` revealed that ELF mapping consumed ~193M cycles even for an 85KB binary. Fine-grained instrumentation of `vmm_create_address_space()`, ASLR CSPRNG generation, `elf_load_into()`, and VMA setup isolated the sub-components:

| Sub-component | Cycles (TCG) | Cycles (KVM) | % of Mapping Cost |
| :--- | :---: | :---: | :---: |
| PML4 Allocation & Zeroing (`vmm_create_address_space`) | 73,952 cycles | 7,616 cycles | ~0.04% |
| ASLR CSPRNG Entropy Generation (`random_u32` x4) | 33,312 cycles | 3,264 cycles | ~0.02% |
| VMA Setup (`vma_create` / `vma_insert`) | 83,392 cycles | 8,064 cycles | ~0.04% |
| Stack Page Allocation & Zeroing (`vmm_map_user_page`) | 228,000 cycles | 16,992 cycles | ~0.12% |
| AUXV, argv, envp Array Construction | 24,768 cycles | 3,680 cycles | ~0.01% |
| **Graphical Framebuffer VRAM Scroll (`fb_backend_scroll`)** | **~192,500,000 cycles** | **—** | **~99.77%** |

**Root Cause**: In `src/elf.c`, binary validation diagnostics were emitted via `terminal_writestring()` (`[elf] valid ELF64/x86-64 binary, type=... \n`) to the active graphical framebuffer text console. Every newline character triggered `fb_backend_scroll()`, which performed a 3.1 MB shadow buffer shift (`memmove` of 1024x768x32bpp) followed by a synchronous 3.1 MB MMIO write over the PCI bus to VESA video RAM (`0xffffffffa0000000`).

### 3.2 Resolution & Verified Speedup
- **Fix**: Replaced graphical framebuffer writes in Ring 0 binary loading hot paths with `serial_printf()`.
- **Outcome**: ELF mapping overhead dropped from **192,983,072 cycles to 1,087,584 cycles** under TCG (a **177x speedup**) and **8,590,048 cycles** under KVM.

---

## 4. Stage A.2 & A.3 Implemented Optimizations (Deferred FB Flush + VirtIO-Blk DMA + 2MB Bcache)

The optimizations projected above have now been implemented and measured on both QEMU TCG and KVM:

### 4.1 Console Hot-Path & Deferred Framebuffer Flush (A.2)
- Routine kernel diagnostics (`execve`, `fork`, `scheduler`, syscalls, drivers, daemons) were moved to serial/ring-buffer only, leaving the framebuffer exclusively for boot/panic/userland TTY output.
- The graphical framebuffer console (`src/console.c`) now scrolls in a RAM shadow buffer using 64-bit `rep movsq`/`rep stosq` and marks dirty text rows, flushing dirty rows to VRAM at most once per timer tick (100 Hz) or idle.
- **10,000-line print flood vs concurrent 50ms sleeper (`conbench.elf`, KVM)**:
  - **Before**: `total_ms=52000`, `max_sched_overshoot_ms=80`, `mean_sched_overshoot_ms=80` (88.79s wall)
  - **After**: `total_ms=12600`, `max_sched_overshoot_ms=60`, `mean_sched_overshoot_ms=10` (25.17s wall; **4.1x faster print throughput, 8x lower mean scheduler latency**)

### 4.2 Legacy VirtIO-Blk PCI Driver, 2 MB Hash+LRU Bcache & Header-Only ELF Load (A.3)
- Implemented `src/virtio_blk.c` behind `src/blkdev.c` (DMA virtqueue, shared PCI IRQ 11 chaining with `virtio-net`, sleep wait-queue completion, multi-sector chained transfers up to 128 KB, `VIRTIO_BLK_T_FLUSH`, strict bounds validation; ATA PIO preserved as automatic fallback).
- Expanded `bcache` (`src/bcache.c`) to 2048 KB configurable (4096 × 512 B blocks, 2048-bucket O(1) hash + LRU, 16–32 KB sequential read-ahead, coalesced 128 KB dirty writeback) and switched `SYS_EXEC` to header-only 16 KB ELF inspection with demand-paged segments.

#### 100 MB Sequential Raw Disk Throughput (`blktest.elf`, `verify_errs=0`)
| Driver & Accel | Transfer Size | Write Time (Throughput) | Read Time (Throughput) | Completion |
| :--- | :---: | :---: | :---: | :---: |
| **virtio-blk (KVM)** | 100 MB | **240 ms (416.6 MB/s)** | **140 ms (714.2 MB/s)** | 1,706 reqs / 1,706 IRQs (DMA) |
| **virtio-blk (TCG)** | 100 MB | **190 ms (526.3 MB/s)** | **180 ms (555.5 MB/s)** | 1,706 reqs / 1,706 IRQs (DMA) |
| **ata-pio (TCG)** | 100 MB | 19,280 ms (5.1 MB/s) | 18,910 ms (5.2 MB/s) | Per-word PIO |
| **ata-pio (KVM)** | 10 MB* | 34,220 ms (0.29 MB/s) | 37,880 ms (0.26 MB/s) | ~5.2M PIO VMEXITs |

*\*ATA PIO under KVM incurs ~262,144 `inw`/`outw` VMEXITs per 512 KB (~721s projected for 100 MB); measured at 10 MB.*

#### Dynamic Binary `execve` & Per-Page-Fault Cost (`hello_dyn` & `busybox_dyn true`): BEFORE vs AFTER
| Binary & Mode | `execve` Cycles (BEFORE: ATA PIO) | `execve` Cycles (AFTER: virtio-blk + 2MB bcache + hdr-only) | Speedup | Mean Cycles/Page Fault (BEFORE → AFTER) |
| :--- | :---: | :---: | :---: | :---: |
| **`hello_dyn` (KVM)** | 10,294,918,081 | **51,639,008** | **199x** | 45,709,995 → **654,435** (70x) |
| **`busybox_dyn true` (KVM)** | 24,629,941,503 | **12,786,623** | **1,926x** | 49,590,799 → **251,994** (197x) |
| **`hello_dyn` (TCG)** | 1,127,680,117 | **15,657,216** | **72x** | 6,266,155 → **995,334** (6.3x) |
| **`busybox_dyn true` (TCG)** | 2,620,180,725 | **8,542,165** | **307x** | 6,758,566 → **823,664** (8.2x) |

