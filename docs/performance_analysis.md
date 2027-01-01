# Where the time goes

> **Historical:** the state at commit a327560, before anything was made faster. What was done about it is in [performance.md](performance.md#what-was-improved).

The ten rows of [performance.md](performance.md) with the worst ratio to Linux, looked at with `prof` and `trace`. The lists and flame graphs are in
[bench_results/2026-12-31/analysis](../bench_results/2026-12-31/analysis). They come from a kernel with `PROFILE=1`.

| | Row | Times Linux | Where the time goes |
|---:|:---|---:|:---|
| 1 | tcp_64KB | does not end | Stuck: the same packet is sent again every 1.7 s and never accepted |
| 2 | vfork_exec_wait | 431 | 96 % writing the kernel's log to the serial port (`serial_putc`) |
| 3 | read_rand4k_disk | 423 | 64 % waiting for the disk. 6,181 disk requests for 8,192 reads, 150 µs each. A third of the processor time is `fat_get_entry` |
| 4 | posix_spawn_wait | 368 | 96 % log |
| 5 | fault_file | 297 | 65 % waiting for the disk. Of the processor time 36 % `pmm_alloc_frame`, about a quarter the disk interrupt |
| 6 | fork_exec_wait | 289 | 95 % log |
| 7 | write_rand4k_disk | 122 | 63 % waiting: a write of 4 KB first reads. A third of the processor time is `fat_get_entry` |
| 8 | create_unlink_10k_tmpfs | 74 | 85 % `kmalloc`, which walks along the heap |
| 9 | fork_wait | 66 | 95 % log |
| 10 | read_seq_disk | 39 | 81 % waiting for the disk, one request at a time |

## The causes, by how many rows they explain

1. **The log** (rows 2, 4, 6, 9, and the intent bus, the audit log and agents). About 1 KB for each program start, one character at a time, each of them several exits from the
   virtual machine. Without it `fork_exec_wait` takes 0.18 ms instead of 21 ms.
2. **No cache for the contents of files** (3, 5, 7, 10). There are 2 MB for the whole disk, in pieces of 512 bytes, and one request to the disk at a time. Linux answers these rows from memory.
3. **Searching from the start.** Three places look at everything instead of remembering:
   - `pmm_alloc_frame` tests one page after the other, from the first page of the memory. The more memory is in use, the longer it takes: 46 µs for a page fault when a model of 100 MB is loaded, 2.7 µs in an empty system.
   - `kmalloc` goes through all blocks of the heap and checks each (8).
   - `fat_get_entry` follows the chain of a file from its first cluster for each read (3, 7).
4. **TCP forgets a part of a packet** (1), see below.

Further down the list: pipes copy byte by byte (two thirds of `pipe_1MB`), and each system call looks through the process table for ended threads
(32 % of `syscall_null`) and searches its number in the table of rules (9 %).

## Questions that were open

**Why does a TCP stream inside MyOS never end?** The receiver has a buffer. When a packet does not fit, it takes the part that fits and moves its position by that much. The
sender has not got the answer it waits for and repeats the packet from its start. The receiver only accepts a packet that starts exactly at its
position, drops this one, and sends no answer. The trace shows it: 21 times the same packet, every 1.7 s, while the receiver waits for data.

**Why is a language model slower at writing than in Linux?** For each word llama.cpp takes memory with `mmap` and returns it. After loading, 50,803 page faults of 46 µs took
a third of the time, most of it in `pmm_alloc_frame`. Reading a prompt works in large steps and is not affected.

**Why does a call to a model on the host take 57 ms?** 37 ms pass on the host, see [performance.md](performance.md). Of the remaining 18 ms, 12 are one interrupt of the serial port that reads
the answer byte by byte, and about 5 are two entries of the audit log, because of the log on the serial port.

## What the first explanations got wrong

They were read from the source, before there was a profiler:

- *Folders with many files in tmpfs are slow because names are searched one after the other.* That takes 4 %. The heap takes 85 %.
- *A system call is slow because of `iretq` and saving registers.* The largest part is the walk through the process table.

## Also found

- `sleep` could end up to 10 ms too early: 289.6 ms instead of 300. Fixed since.
