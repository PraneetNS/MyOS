# Performance

> **Verified against:** v0.11.0-35-ga327560 (a327560)

How fast MyOS is, measured against Linux on the same virtual machine. **MyOS is slower in most rows, in some by a
factor of hundreds.** Nothing has been optimized for these numbers yet: this is the starting point.

## Results

AMD Ryzen 7 6800HS, QEMU 10.2.1, KVM inside WSL 2, one virtual processor, 1 GB, measured on 2026-12-31. Raw samples: [bench_results/2026-12-31](../bench_results/2026-12-31). *worst* is the slowest of 31 samples, *spread* the standard
deviation. The first Linux column runs with `mitigations=off`, because MyOS has no protection against processor bugs such as
Meltdown and Spectre either. The last one is Linux as Alpine starts it. Where MyOS wins only against that one, it wins by
leaving out a protection, not by being faster.

<!-- kvm -->
| Benchmark | myos | worst | spread | linux | ratio | verdict | linux-default | ratio | verdict |
|:---|---:|---:|---:|---:|---:|:---|---:|---:|:---|
| syscall_null | 397 ns | 439 ns | 4% | 49 ns | 8.03 | slower | 175 ns | 2.27 | slower |
| clock_gettime | 483 ns | 610 ns | 7% | 24 ns | 20 | slower | 27 ns | 18 | slower |
| clock_gettime_syscall | 468 ns | 574 ns | 6% | 95 ns | 4.95 | slower | 279 ns | 1.68 | slower |
| sleep_1ms | 9995.7 µs | 10.2 ms | 1% | 1114.9 µs | 8.97 | slower | 1129.4 µs | 8.85 | slower |
| switch_process | 1808 ns | 2202 ns | 5% | 1007 ns | 1.79 | slower | 3121 ns | 0.58 | faster |
| switch_thread | 1767 ns | 1975 ns | 3% | 859 ns | 2.06 | slower | 3370 ns | 0.52 | faster |
| switch_futex | 1742 ns | 1913 ns | 3% | 782 ns | 2.23 | slower | 2701 ns | 0.64 | faster |
| pipe_1B | 0.86 MB/s | 0.70 MB/s | 7% | 3.90 MB/s | 4.52 | slower | 1.34 MB/s | 1.56 | slower |
| pipe_4KB | 349 MB/s | 302 MB/s | 3% | 5,889 MB/s | 17 | slower | 2,512 MB/s | 7.20 | slower |
| pipe_1MB | 367 MB/s | 268 MB/s | 5% | 8,872 MB/s | 24 | slower | 5,174 MB/s | 14 | slower |
| unix_rtt | 3663 ns | 4082 ns | 3% | 2886 ns | 1.27 | slower | 8168 ns | 0.45 | faster |
| unix_64KB | 414 MB/s | 311 MB/s | 6% | 10,125 MB/s | 24 | slower | 6,524 MB/s | 16 | slower |
| tcp_rtt | 5041 ns | 5454 ns | 2% | 5431 ns | 0.93 | faster | 13.5 µs | 0.37 | faster |
| tcp_64KB | failed: not finished in 40 s |  |  | 7,831 MB/s |  | not comparable | 4,417 MB/s |  | not comparable |
| fork_wait | 2293.9 µs | 2691.5 µs | 5% | 34.6 µs | 66 | slower | 62.4 µs | 37 | slower |
| fork_exec_wait | 21.1 ms | 22.2 ms | 3% | 73.1 µs | 289 | slower | 133.0 µs | 159 | slower |
| vfork_exec_wait | 21.0 ms | 25.3 ms | 6% | 48.7 µs | 431 | slower | 89.8 µs | 234 | slower |
| posix_spawn_wait | 20.6 ms | 22.9 ms | 3% | 56.0 µs | 368 | slower | 100.4 µs | 205 | slower |
| thread_create_join | 55.7 µs | 63.6 µs | 4% | 12.1 µs | 4.60 | slower | 28.0 µs | 1.99 | slower |
| mmap_munmap | 1589 ns | 2250 ns | 9% | 1028 ns | 1.55 | slower | 2756 ns | 0.58 | faster |
| fault_anon | 2676 ns | 4635 ns | 13% | 696 ns | 3.85 | slower | 1459 ns | 1.83 | slower |
| fault_file | 25.6 µs | 65.2 µs | 38% | 86 ns | 297 | slower | 188 ns | 137 | slower |
| fault_cow | 3850 ns | 3992 ns | 2% | 1148 ns | 3.36 | slower | 2199 ns | 1.75 | slower |
| malloc_free | 124 ns | 138 ns | 3% | 107 ns | 1.16 | slower | 168 ns | 0.74 | faster |
| memcpy_4KB | 103,859 MB/s | 92,060 MB/s | 2% | 102,217 MB/s | 0.98 | equal within noise | 103,244 MB/s | 0.99 | equal within noise |
| memcpy_4MB | 44,441 MB/s | 29,861 MB/s | 8% | 51,879 MB/s | 1.17 | slower | 42,259 MB/s | 0.95 | equal within noise |
| memset_4MB | 89,181 MB/s | 79,714 MB/s | 2% | 90,537 MB/s | 1.02 | equal within noise | 86,511 MB/s | 0.97 | equal within noise |
| create_disk | 15.4 µs | 17.1 µs | 4% | 9789 ns | 1.57 | slower | 28.9 µs | 0.53 | faster |
| unlink_disk | 4156 ns | 4738 ns | 3% | 2501 ns | 1.66 | slower | 9802 ns | 0.42 | faster |
| create_tmpfs | 3643 ns | 5487 ns | 12% | 1337 ns | 2.72 | slower | 5859 ns | 0.62 | faster |
| unlink_tmpfs | 918 ns | 968 ns | 2% | 1072 ns | 0.86 | faster | 6243 ns | 0.15 | faster |
| create_unlink_10k_disk | 836.2 µs | 972.3 µs | 16% | 733.3 µs | 1.14 | too few samples | 2030.3 µs | 0.41 | too few samples |
| create_unlink_10k_tmpfs | 263.2 µs | 277.4 µs | 3% | 3580 ns | 74 | slower | 8430 ns | 31 | slower |
| stat_disk | 3318 ns | 3811 ns | 3% | 385 ns | 8.61 | slower | 1289 ns | 2.57 | slower |
| stat_tmpfs | 692 ns | 722 ns | 2% | 310 ns | 2.23 | slower | 987 ns | 0.70 | faster |
| readdir_disk | 1262 ns | 1314 ns | 2% | 76 ns | 17 | slower | 187 ns | 6.75 | slower |
| readdir_tmpfs | 858 ns | 950 ns | 3% | 45 ns | 19 | slower | 101 ns | 8.46 | slower |
| read_seq_disk | 613 MB/s | 540 MB/s | 5% | 23,947 MB/s | 39 | slower | 17,301 MB/s | 28 | slower |
| write_seq_disk | 425 MB/s | 402 MB/s | 4% | 5,946 MB/s | 14 | slower | 4,839 MB/s | 11 | slower |
| write_seq_fsync_disk | 261 MB/s | 180 MB/s | 11% | 508 MB/s | 1.95 | slower | 495 MB/s | 1.90 | slower |
| read_rand4k_disk | 27 MB/s | 18 MB/s | 13% | 11,211 MB/s | 423 | slower | 5,843 MB/s | 220 | slower |
| write_rand4k_disk | 34 MB/s | 29 MB/s | 42% | 4,115 MB/s | 122 | slower | 2,398 MB/s | 71 | slower |
| read_seq_tmpfs | 26,298 MB/s | 16,009 MB/s | 21% | 20,697 MB/s | 0.79 | faster | 15,591 MB/s | 0.59 | faster |
| write_seq_tmpfs | 24,983 MB/s | 15,584 MB/s | 14% | 14,806 MB/s | 0.59 | faster | 11,428 MB/s | 0.46 | faster |
| read_rand4k_tmpfs | 7,132 MB/s | 5,301 MB/s | 10% | 13,501 MB/s | 1.89 | slower | 7,202 MB/s | 1.01 | equal within noise |
| epoll_1 | 2136 ns | 2380 ns | 3% | 304 ns | 7.04 | slower | 1015 ns | 2.11 | slower |
| epoll_100 | 2457 ns | 2828 ns | 5% | 313 ns | 7.85 | slower | 1093 ns | 2.25 | slower |
| epoll_10k | failed: only 123 of 10000 descriptors: No file descriptors available |  |  | 469 ns |  | not comparable | 1386 ns |  | not comparable |

ratio: time of the first divided by time of the other, so 2.00 means twice as slow.
myos against linux: 2 equal within noise, 4 faster, 2 not comparable, 39 slower, 1 too few samples
myos against linux-default: 4 equal within noise, 14 faster, 2 not comparable, 27 slower, 1 too few samples
<!-- /kvm -->

Against Linux without mitigations, MyOS is faster in four rows: reading and writing large files in memory, deleting files there, and
small TCP messages inside the machine.

### Where MyOS is slower, and why

Measured with the profiler and the tracer. The details are in [performance_analysis.md](performance_analysis.md).

| What | Against Linux | Reason |
|:---|---:|:---|
| Starting a program | 290 to 430 times | The kernel writes about 1 KB of statistics to the serial port for each program. With that log left out, `fork_exec_wait` takes 0.18 ms and not 21 ms, 2.5 times the time of Linux ([samples](../bench_results/2026-12-31/experiments/myos-without-kernel-log.json)) |
| Random reads of a file | about 420 times | Three of four reads go to the disk, because the cache has 2 MB and the file 8. Each takes 150 µs. Finding the place in the file, by following the chain of the FAT from its start, takes another 30 % of the processor time |
| Page faults in a file | about 300 times | No page cache, so the processor waits for the disk 65 % of the time. More than a third of the rest is the search for a free page, which starts at the first page of the memory each time |
| Folder with 10,000 files in tmpfs | about 70 times | `kmalloc` goes through all blocks of the heap one by one: 85 % of the time. Searching the names takes 4 % |
| A TCP stream inside the machine | does not finish | When the buffer of the receiver is almost full, it takes a part of a packet. The sender repeats the whole packet, the receiver drops it as unexpected and says nothing, forever |
| Pipes and Unix sockets with large pieces | 17 to 24 times | They copy one byte at a time: two thirds of the time |
| `clock_gettime` | about 20 times | A system call; Linux answers it without one. The result also has steps of 10 ms |
| A system call that does nothing | about 8 times | Each one looks through the whole process table for ended threads (a third of the time), and searches its number in the list of rules (9 %) |
| Sleeping 1 ms | takes 10 ms | The timer ticks 100 times a second |
| 10,000 descriptors in `epoll` | not possible | A process can have 128 |

### The whole system

<!-- system -->
| | myos | myos-tiny | linux |
|:---|---:|---:|---:|
| Start of QEMU to the prompt | 0.85 s (0.81 to 0.92) | 0.23 s (0.20 to 0.28) | 0.69 s (0.62 to 0.94) |
| First line of the kernel to the prompt | 0.34 s (0.34 to 0.36) | 0.11 s (0.09 to 0.14) |  |
| Kernel file | 746 KB | 315 KB | 13204 KB (compressed) |
| RAM in use at the prompt | 15.9 MB | 696 KB | 129.0 MB |
| RAM for each sleeping process | 124 KB | not measured | not measured |
| Host processor use while idle | 1.3% | 1.2% | 4.2% |
<!-- /system -->

### Processes, threads, desktop

A normal MyOS is running with its services, which already take part of its 128 places for processes and threads. Linux was stopped at 5,000.

<!-- limits -->
| | MyOS | Linux |
|:---|---:|---:|
| More processes | 114 | 5000 (stopped there) |
| More threads | 113 | 5000 (stopped there) |
| Memory for each forked process that sleeps | 124 KB | 61 KB |
| Memory for each sleeping thread | 68 KB | 25 KB |
| Start of QEMU to the desktop | 2.81 s (2.74 to 2.92) | |
| RAM in use with the desktop | 30.3 MB | |
<!-- /limits -->

### What only MyOS has

The last two columns come from experiments with changed kernels: one that does not print its log to the serial port, and one in which
flow control does nothing.

<!-- bus -->
| | median | worst | samples | without the kernel's log | without flow control |
|:---|---:|---:|---:|---:|---:|
| bus_echo | 2.7 ms | 3.3 ms | 40 | 118.1 µs | 2.4 ms |
| skill_sys_time | 5.2 ms | 7.3 ms | 40 | 476.6 µs | 4.9 ms |
| skill_fs_read_1KB | 4.7 ms | 5.4 ms | 40 | 386.5 µs | 5.0 ms |
| read_1KB_directly | 4247 ns | 4846 ns | 31 | 4422 ns | 4138 ns |
| model_status | 2.5 ms | 4.6 ms | 40 | 142.2 µs | 2.5 ms |
| model_complete_host | 57.4 ms | 114.4 ms | 40 | 54.2 ms | 57.7 ms |
| agent_create_kill | 1.5 ms | 2.0 ms | 31 | 3316 ns | 1.5 ms |
| agent_create_run_kill | 3.7 ms | 4.1 ms | 31 | 94.4 µs | 3.6 ms |
| syscall_null_outside | 427 ns | 521 ns | 31 | 380 ns | 374 ns |
| syscall_null_in_agent | 447 ns | 716 ns | 31 | 383 ns | 379 ns |
| open_close_outside | 4063 ns | 4834 ns | 31 | 3325 ns | 3567 ns |
| open_close_in_agent | 3896 ns | 4534 ns | 31 | 3493 ns | 3771 ns |
| stat_outside | 4123 ns | 4931 ns | 31 | 3614 ns | 3983 ns |
| stat_in_agent | 4236 ns | 5657 ns | 31 | 4173 ns | 4037 ns |
| audit_append | 1.2 ms | 1.5 ms | 31 | 1004 ns | 1.2 ms |
| pipe_byte_no_labels | 1168 ns | 1293 ns | 31 | 1240 ns | 1143 ns |
| pipe_byte_labels | 1172 ns | 1306 ns | 31 | 1278 ns | 1140 ns |
<!-- /bus -->

- `bus_echo` is a call to a skill that answers at once: program, bus, skill, bus, program.
- `model_complete_host` goes to a stand-in for a model on the host that answers at once, through the serial port. It is the cost of the way, without a model.
- `..._outside` and `..._in_agent` are the same calls by an ordinary program and by an agent with rules for files.
- The bus takes at most 50 calls per second from one program, so its calls were timed one by one with pauses.

What this says:

- **The kernel's log is almost the whole cost.** Each audit entry is also printed to the serial port. Without that, an entry takes 1 µs and not
  1.2 ms, a call over the bus 0.12 ms and not 2.7 ms, and making and ending an agent 3 µs and not 1.5 ms.
- **Capability checks** cost little: the calls inside and outside an agent differ by 0.6 µs at most, and sometimes the agent is the faster one.
- **Flow control** too: a byte through a pipe takes 1.17 µs, and 1.14 µs in a kernel where flow control does nothing.
- Reading 1 KB through the `fs.read` skill takes about 1,000 times as long as reading it directly, and still about 90 times without the log.
- **The way to a model on the host** takes 57 ms, but 37 of them are not MyOS: QEMU passes the bytes of the serial port on in small pieces, and
  TCP on the host holds them back for 40 ms. With `nodelay=on` behind the address of `-serial tcp:...` a call takes 18 ms. 12 ms of these are one
  interrupt that reads the answer byte by byte.

### Language models

llama.cpp on one processor with AVX2, the same static program and model files in both systems, 32 requests of about 200 tokens with up to 32 tokens
of answer. In each pair of requests the second starts like the first, so the worker can keep what it has already read.

<!-- models -->
| | MyOS | Linux | ratio |
|:---|---:|---:|---:|
| **smollm2-135m-instruct-q4_k_m.gguf** | | | |
| Writing | 67 tokens/s | 81 tokens/s | 1.21 |
| Reading a new prompt | 161 tokens/s | 154 tokens/s | 0.96 |
| Prompt with a new start | 1240 ms | 1295 ms | 0.96 |
| Prompt with the same start as the one before | 50 ms | 49 ms | 1.02 |
| Memory, as the worker reports it | 178 MB | 186 MB | |
| **qwen2.5-0.5b-instruct-q4_k_m.gguf** | | | |
| Writing | 16 tokens/s | 27 tokens/s | 1.75 |
| Reading a new prompt | 55 tokens/s | 54 tokens/s | 0.98 |
| Prompt with a new start | 3635 ms | 3724 ms | 0.98 |
| Prompt with the same start as the one before | 140 ms | 148 ms | 0.95 |
| Memory, as the worker reports it | 495 MB | 611 MB | |
<!-- /models -->

- **Writing is slower in MyOS**, by about a fifth with the small model and by 40 % with the larger one. llama.cpp takes and returns memory for each word, and page faults
  cost it a third of its time ([analysis](performance_analysis.md)). The speed also
  changes from start to start: a [second run](../bench_results/2026-12-31/myos-models-second-run.json) gave 69 against 84 and 14 against 23 tokens per second.
- **Reading a prompt** is equally fast.
- **Keeping what was read** makes a prompt with the same start about 25 times faster to read, in both systems.
- Both systems wrote exactly the same texts. The clock of MyOS has steps of 10 ms, which matters for the shortest times.

## Looking inside: trace and prof

Both programs run in MyOS and record what happens while a command runs. Agents cannot use them, because they show what all others do.

| | In MyOS | On the host |
|:---|:---|:---|
| What happened when | `trace -o /home/t.txt COMMAND` | `tools/trace_view.py t.txt`: a summary; `--json` for [Perfetto](https://ui.perfetto.dev) and chrome://tracing; `--svg` a timeline |
| System calls, counted | `trace -c COMMAND` | |
| Where the processor spends its time | `prof -o /home/p.txt COMMAND` | `tools/flamegraph.py p.txt`: a list; `-o f.svg` a flame graph; `--user NAME=PROGRAM` for the symbols of a program |

- `tools/bench/analyse.py --out DIR NAME...` does both for a benchmark.
- **Events**: system calls, task switches, wake-ups, page faults, interrupts, waiting for locks, disk requests and network packets, with the cycle
  counter. They go to a ring buffer of 2 MB (`-k`), so the oldest are lost in a long run. `-e` chooses kinds.
- **Off means off**: a trace point is a no-op of five bytes that becomes a jump when tracing starts. The cost cannot be measured: kernels without
  any trace points that were only shifted by some bytes in memory needed 1353 to 1464 cycles for the smallest system call, the one with them 1398.
- **Samples** come from the cycle counter of the processor (AMD only so far; others could not be tested) through an interrupt that nothing can block.
  Without the counter the timer is used, 1000 times a second. It does not see code that runs with interrupts switched off; that time is shown where they are
  switched on again.
- **Whole kernel stacks** need `make PROFILE=1`, which keeps frame pointers. That costs up to a quarter in some system calls, so the normal kernel only shows its innermost
  function and the stack of the program. Programs need `-fno-omit-frame-pointer`. The direct caller of a function that calls nothing is missing in either case.
- The files are `/proc/trace`, `/proc/profile` and `/proc/syscalls` (with a histogram of times for each call). Writing `start` and `stop` controls them.

## With emulation (TCG)

**These are numbers of the emulator, not of a processor.** They show what somebody without KVM sees.

<!-- tcg -->
| Benchmark | myos | worst | spread | linux | ratio | verdict |
|:---|---:|---:|---:|---:|---:|:---|
| syscall_null | 8281 ns | 12.4 µs | 11% | 521 ns | 16 | slower |
| clock_gettime | 8420 ns | 9952 ns | 12% | 77 ns | 109 | slower |
| clock_gettime_syscall | 8225 ns | 9119 ns | 4% | 738 ns | 11 | slower |
| sleep_1ms | 9998.7 µs | 10.3 ms | 1% | 1193.1 µs | 8.38 | slower |
| switch_process | 58.8 µs | 65.9 µs | 5% | 51.2 µs | 1.15 | equal within noise |
| switch_thread | 59.9 µs | 69.5 µs | 6% | 13.7 µs | 4.36 | slower |
| switch_futex | 51.2 µs | 57.8 µs | 4% | 10.7 µs | 4.79 | slower |
| pipe_1B | 0.10 MB/s | 0.03 MB/s | 17% | 0.22 MB/s | 2.33 | slower |
| pipe_4KB | 25 MB/s | 22 MB/s | 4% | 75 MB/s | 3.03 | slower |
| pipe_1MB | 27 MB/s | 25 MB/s | 3% | 92 MB/s | 3.37 | slower |
| unix_rtt | 123.8 µs | 152.1 µs | 6% | 162.4 µs | 0.76 | faster |
| unix_64KB | 51 MB/s | 41 MB/s | 7% | 101 MB/s | 1.97 | slower |
| tcp_rtt | 144.7 µs | 235.7 µs | 16% | 259.8 µs | 0.56 | faster |
| tcp_64KB | failed: not finished in 40 s |  |  | 94 MB/s |  | not comparable |
| fork_wait | 1726.0 µs | 2253.5 µs | 10% | 1436.2 µs | 1.20 | slower |
| fork_exec_wait | 7137.4 µs | 9524.8 µs | 8% | 3149.2 µs | 2.27 | slower |
| vfork_exec_wait | 7103.8 µs | 10.2 ms | 13% | 2093.7 µs | 3.39 | slower |
| posix_spawn_wait | 6997.2 µs | 8185.0 µs | 6% | 2411.1 µs | 2.90 | slower |
| thread_create_join | 894.3 µs | 1271.7 µs | 10% | 465.2 µs | 1.92 | slower |
| mmap_munmap | 26.6 µs | 42.0 µs | 20% | 21.1 µs | 1.26 | slower |
| fault_anon | 33.3 µs | 39.6 µs | 6% | 16.5 µs | 2.02 | slower |
| fault_file | 101.4 µs | 226.9 µs | 38% | 1501 ns | 68 | slower |
| fault_cow | 44.1 µs | 47.6 µs | 4% | 32.9 µs | 1.34 | slower |
| malloc_free | 1165 ns | 1377 ns | 8% | 1785 ns | 0.65 | faster |
| memcpy_4KB | 3,825 MB/s | 3,405 MB/s | 5% | 3,823 MB/s | 1.00 | equal within noise |
| memcpy_4MB | 3,882 MB/s | 3,197 MB/s | 5% | 2,740 MB/s | 0.71 | faster |
| memset_4MB | 4,286 MB/s | 3,803 MB/s | 4% | 3,543 MB/s | 0.83 | faster |
| create_disk | 239.9 µs | 263.4 µs | 3% | 246.3 µs | 0.97 | equal within noise |
| unlink_disk | 62.5 µs | 81.6 µs | 9% | 75.4 µs | 0.83 | faster |
| create_tmpfs | 46.1 µs | 60.7 µs | 10% | 32.9 µs | 1.40 | slower |
| unlink_tmpfs | 15.2 µs | 16.7 µs | 6% | 28.5 µs | 0.53 | faster |
| create_unlink_10k_disk | failed: not finished in 40 s |  |  | failed |  | not comparable |
| create_unlink_10k_tmpfs | 1543.6 µs | 1543.6 µs | 0% | 69.5 µs | 22 | too few samples |
| stat_disk | 46.6 µs | 64.0 µs | 13% | 6603 ns | 7.05 | slower |
| stat_tmpfs | 14.0 µs | 17.0 µs | 15% | 4992 ns | 2.81 | slower |
| readdir_disk | 22.8 µs | 25.9 µs | 7% | 1324 ns | 17 | slower |
| readdir_tmpfs | 12.5 µs | 21.9 µs | 17% | 636 ns | 20 | slower |
| read_seq_disk | 264 MB/s | 192 MB/s | 7% | 340 MB/s | 1.29 | slower |
| write_seq_disk | 206 MB/s | 150 MB/s | 11% | 345 MB/s | 1.67 | slower |
| write_seq_fsync_disk | 172 MB/s | 125 MB/s | 10% | 172 MB/s | 1.00 | equal within noise |
| read_rand4k_disk | 6.23 MB/s | 5.37 MB/s | 7% | 338 MB/s | 54 | slower |
| write_rand4k_disk | 6.52 MB/s | 5.05 MB/s | 13% | 303 MB/s | 47 | slower |
| read_seq_tmpfs | 2,285 MB/s | 1,894 MB/s | 9% | 414 MB/s | 0.18 | faster |
| write_seq_tmpfs | 2,605 MB/s | 1,986 MB/s | 8% | 386 MB/s | 0.15 | faster |
| read_rand4k_tmpfs | 512 MB/s | 407 MB/s | 6% | 356 MB/s | 0.70 | faster |
| epoll_1 | 34.8 µs | 43.8 µs | 10% | 3690 ns | 9.44 | slower |
| epoll_100 | 45.7 µs | 51.1 µs | 9% | 4076 ns | 11 | slower |
| epoll_10k | failed: only 123 of 10000 descriptors: No file descriptors available |  |  | 5216 ns |  | not comparable |

ratio: time of the first divided by time of the other, so 2.00 means twice as slow.
myos against linux: 4 equal within noise, 10 faster, 3 not comparable, 30 slower, 1 too few samples
<!-- /tcg -->

## Method

`make bench` for the table at the top, `tools/bench/system.py` for the whole system, `tools/bench/myos.py` for the rest (they need KVM, `musl-gcc`, `xorriso`, `unsquashfs`, `mtools`; it downloads Alpine once and compares its checksum).

- **One program**, [tools/bench/bench.c](../tools/bench/bench.c), a static musl binary. The same file runs in both guests, on the same FAT32 disk image.
- **Equal machines**: `-machine pc -smp 1 -m 1024 -cpu host`, KVM, `virtio-blk-pci`. The options are in each result file. The virtual processor
  has a host core of its own, the rest of QEMU another one.
- **Time** is the cycle counter of the processor, because the clock of MyOS has steps of 10 ms. The counter runs at a constant rate and both guests read the same one.
- Each benchmark runs in a process of its own. It first looks for a number of rounds that takes about 8 ms, which also warms up the caches, and then takes 31 samples. Slow ones stop after 10 seconds with fewer, and everything ends after 40.
- **Verdict**: "faster" or "slower" only if the 95 % interval of the ratio (bootstrap over the samples) lies more than 5 % away from 1.

### What to keep in mind

- The host is WSL 2, itself a virtual machine. Leaving the guest costs more there than on bare Linux, and MyOS leaves it more often.
- Linux uses FAT32 here because MyOS does. On ext4 it would do better.
- "RAM in use" of Linux contains its start-up file system, which stays in memory in this setup.
- One processor only: MyOS does not use more.

### In CI

- **Each pull request**: [tools/bench/ci.sh](../tools/bench/ci.sh) builds the base branch too and measures both kernels in turns on the same machine. The build fails if a key
  number gets worse by more than its tolerance (10 %, or more where a kernel that was only shifted in memory differs more) in [tolerances.json](../tools/bench/tolerances.json), with the friendly end of the 95 % interval.
- **Each night**: all benchmarks against Alpine. The table is in the summary of the run, the samples are an artifact.
