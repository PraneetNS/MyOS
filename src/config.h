#ifndef CONFIG_H
#define CONFIG_H

/*
 * Table sizes and optional parts of the kernel, for both builds.
 *
 * `make` builds the normal kernel, `make TINY=1` the one for machines with 1.5 to 64 MB
 * of RAM (docs/tiny.md). All limits that differ between the two belong here. Limits are
 * hard: when a table is full, the call that needs an entry fails with an error.
 */

#include <stdint.h>

#ifdef MYOS_TINY

/* Parts that are left out. src/tiny.c has the few functions that others still call. */
#define CONFIG_TRACE             0          /* trace points, profiler, system call statistics */
#define CONFIG_NET               0          /* TCP/IP, UDP, virtio-net */
#define CONFIG_DISPLAY           0          /* framebuffer console, fonts, keyboard, mouse */
#ifndef CONFIG_VERBOSE
#define CONFIG_VERBOSE           0          /* diagnostics on the serial port, see serial.h */
#endif

/* Memory */
#define CONFIG_MAX_RAM           (64ULL << 20)
#define CONFIG_LOW_RESERVED      0x1000ULL  /* the BIOS is not used again: only keep page 0 */
#define CONFIG_KHEAP_CHUNK       8192       /* smallest growth step */
#define CONFIG_KHEAP_INITIAL     1          /* steps taken at boot */
#define CONFIG_KHEAP_TRIM        1          /* give free chunks back to the frame allocator */
#define CONFIG_SHARE_FILE_PAGES  1          /* processes share read-only pages of one file */
#define CONFIG_OOM_LARGEST       1          /* out of memory: end the largest process, not the one that asked */

/* Processes */
#define CONFIG_PROCESSES         16
#define CONFIG_STATIC_GROUPS     0          /* thread groups: a table, or from the heap */
#define CONFIG_KSTACK_SIZE       12288
#define CONFIG_USER_STACK_TOP    0x0FFFE000ULL /* below the heap: shares two page tables with the program */
#define CONFIG_FAULT_STACK       2048       /* double fault, NMI, machine check */
#define CONFIG_FPU_STATE         512        /* x87 and SSE; AVX needs 832 and stays off */
#define CONFIG_FDS               32
#define CONFIG_CWD_MAX           256
#define CONFIG_PATH_MAX          256
#define CONFIG_POLL_CHANNELS     16
#define CONFIG_FUTEX_WAITERS     16
#define CONFIG_MUTEX_WAITERS     16         /* at least CONFIG_PROCESSES */
#define CONFIG_EXEC_ARGS         32
#define CONFIG_EXEC_ENVS         16
#define CONFIG_EXEC_POOL         4096       /* argument and environment strings */
#define CONFIG_EXEC_HEADER       1024       /* part of the file read for the ELF headers */
#define CONFIG_SPAWN_HEADER      1024       /* the same for programs that the kernel starts */
#define CONFIG_ELF_PHNUM         16

/* Agents */
#define CONFIG_AGENTS            4
#define CONFIG_AUDIT_RING        8192

/* Files and devices */
#define CONFIG_VNODES            64
#define CONFIG_OPEN_FILES        64
#define CONFIG_MOUNTS            8
#define CONFIG_PTYS              1
#define CONFIG_PTY_BUFFER        256
#define CONFIG_TTY_LINE          256
#define CONFIG_TTY_QUEUE         256
#define CONFIG_SERIAL1_BUFFER    1024
#define CONFIG_PIPE_BUFFER       1024
#define CONFIG_PIPE_BUFFER_LARGE 1024
#define CONFIG_EXACT_CLOCK       0
#define CONFIG_VDSO              0
#define CONFIG_UNIX_RING         4096
#define CONFIG_TMPFS_BLOCK       64         /* files up to 4 MB */
#define CONFIG_DISK_REQUEST_KB   4          /* largest single disk transfer */
#define CONFIG_BCACHE_MIN_KB     16
#define CONFIG_BCACHE_DEFAULT_KB 1024       /* upper end of the size chosen from the RAM */
#define CONFIG_BCACHE_MAX_KB     1024
#define CONFIG_BCACHE_RAM_SHARE  48         /* use at most 1/48 of the RAM */
#define CONFIG_BCACHE_BUCKETS    64U
#define CONFIG_BCACHE_GROW_SHARE 0          /* stays as it is */
#define CONFIG_FAT_RUNS          4
#define CONFIG_BLOCK_CACHE_PAGES 4          /* per mounted device other than the root disk */

#else /* normal build */

#define CONFIG_TRACE             1
#define CONFIG_NET               1
#define CONFIG_DISPLAY           1
#define CONFIG_VERBOSE           1

#define CONFIG_MAX_RAM           (16ULL << 30)
#define CONFIG_LOW_RESERVED      0x100000ULL
#define CONFIG_KHEAP_CHUNK       (256 * 1024)
#define CONFIG_KHEAP_INITIAL     ((pmm_total_count() >= 32768U) ? 8U : 4U)
#define CONFIG_KHEAP_TRIM        0
#define CONFIG_SHARE_FILE_PAGES  0
#define CONFIG_OOM_LARGEST       0

#define CONFIG_PROCESSES         128
#define CONFIG_STATIC_GROUPS     1
#define CONFIG_KSTACK_SIZE       65536
#define CONFIG_USER_STACK_TOP    0x00007FFFFFFFE000ULL
#define CONFIG_FAULT_STACK       8192
#define CONFIG_FPU_STATE         832
#define CONFIG_FDS               128
#define CONFIG_CWD_MAX           1024
#define CONFIG_PATH_MAX          1024
#define CONFIG_POLL_CHANNELS     128
#define CONFIG_FUTEX_WAITERS     256
#define CONFIG_MUTEX_WAITERS     32
#define CONFIG_EXEC_ARGS         1024
#define CONFIG_EXEC_ENVS         128
#define CONFIG_EXEC_POOL         98304
#define CONFIG_EXEC_HEADER       16384
#define CONFIG_SPAWN_HEADER      UINT32_MAX
#define CONFIG_ELF_PHNUM         128

#define CONFIG_AGENTS            32
#define CONFIG_AUDIT_RING        65536

#define CONFIG_VNODES            512
#define CONFIG_OPEN_FILES        512
#define CONFIG_MOUNTS            16
#define CONFIG_PTYS              16
#define CONFIG_PTY_BUFFER        4096
#define CONFIG_TTY_LINE          1024
#define CONFIG_TTY_QUEUE         2048
#define CONFIG_SERIAL1_BUFFER    8192
#define CONFIG_PIPE_BUFFER       4096       /* if there is no memory for the large one */
#define CONFIG_PIPE_BUFFER_LARGE (64 * 1024)
#define CONFIG_EXACT_CLOCK       1          /* time stamp counter and timer of the local APIC */
#define CONFIG_VDSO              1          /* programs read the clock without a system call */
#define CONFIG_UNIX_RING         (64 * 1024)
#define CONFIG_TMPFS_BLOCK       1024       /* files up to 64 MB */
#define CONFIG_DISK_REQUEST_KB   128
#define CONFIG_BCACHE_MIN_KB     1024
#define CONFIG_BCACHE_DEFAULT_KB 2048
#define CONFIG_BCACHE_MAX_KB     4096
#define CONFIG_BCACHE_RAM_SHARE  0
#define CONFIG_BCACHE_BUCKETS    2048U      /* at least; a quarter of the blocks it can have */
#define CONFIG_BCACHE_GROW_SHARE 4          /* grows to 1/4 of the RAM while there is plenty, and gives it back */
#define CONFIG_FAT_RUNS          16
#define CONFIG_BLOCK_CACHE_PAGES 32

#endif
#endif
