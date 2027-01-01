# Performance

> **Verified against:** v0.11.0-62-gdeb6acd (deb6acd)

How fast MyOS is, measured against Linux on the same virtual machine. Short version: MyOS is as fast as Linux or faster in nearly half of the rows, among them
switching tasks, starting programs, pipes and page faults. It is slower in the others, usually 1.1 to 4 times, and far slower at writing files.

The first measurement had rows in which MyOS was hundreds of times slower. What was done about it, with the numbers before and after, is in [What was improved](#what-was-improved).

## Results

AMD Ryzen 7 6800HS, QEMU 10.2.1, KVM inside WSL 2, one virtual processor, 1 GB, measured on 2027-01-01. Raw samples: [bench_results/2027-01-01](../bench_results/2027-01-01). *worst* is the slowest of 31 samples, *spread* the standard
deviation. The first Linux column runs with `mitigations=off`, because MyOS has no protection against processor bugs such as
Meltdown and Spectre either. The last one is Linux as Alpine starts it. Where MyOS wins only against that one, it wins by
leaving out a protection, not by being faster.

<!-- kvm -->
| Benchmark | myos | worst | spread | linux | ratio | verdict | linux-default | ratio | verdict |
|:---|---:|---:|---:|---:|---:|:---|---:|---:|:---|
| syscall_null | 168 ns | 199 ns | 5% | 49 ns | 3.42 | slower | 180 ns | 0.94 | equal within noise |
| clock_gettime | 21 ns | 25 ns | 5% | 24 ns | 0.89 | faster | 24 ns | 0.89 | faster |
| clock_gettime_syscall | 211 ns | 261 ns | 6% | 96 ns | 2.20 | slower | 264 ns | 0.80 | faster |
| sleep_1ms | 1335.4 µs | 1488.4 µs | 3% | 1121.9 µs | 1.19 | slower | 1131.3 µs | 1.18 | slower |
| switch_process | 1020 ns | 1136 ns | 3% | 1120 ns | 0.91 | faster | 3009 ns | 0.34 | faster |
| switch_thread | 1005 ns | 1134 ns | 3% | 961 ns | 1.05 | equal within noise | 2939 ns | 0.34 | faster |
| switch_futex | 927 ns | 1006 ns | 2% | 806 ns | 1.15 | slower | 2520 ns | 0.37 | faster |
| pipe_1B | 3.71 MB/s | 0.51 MB/s | 17% | 3.80 MB/s | 1.03 | equal within noise | 1.34 MB/s | 0.36 | faster |
| pipe_4KB | 5,710 MB/s | 3,765 MB/s | 7% | 5,553 MB/s | 0.97 | equal within noise | 2,530 MB/s | 0.44 | faster |
| pipe_1MB | 17,038 MB/s | 14,652 MB/s | 4% | 8,697 MB/s | 0.51 | faster | 5,365 MB/s | 0.31 | faster |
| unix_rtt | 2083 ns | 2270 ns | 2% | 3167 ns | 0.66 | faster | 8497 ns | 0.25 | faster |
| unix_64KB | 17,300 MB/s | 14,426 MB/s | 5% | 9,699 MB/s | 0.56 | faster | 5,537 MB/s | 0.32 | faster |
| tcp_rtt | 3566 ns | 5095 ns | 8% | 5922 ns | 0.60 | faster | 13.7 µs | 0.26 | faster |
| tcp_64KB | 1,654 MB/s | 610 MB/s | 24% | 5,069 MB/s | 3.06 | slower | 4,207 MB/s | 2.54 | slower |
| fork_wait | 37.7 µs | 45.4 µs | 5% | 36.0 µs | 1.05 | equal within noise | 65.4 µs | 0.58 | faster |
| fork_exec_wait | 60.9 µs | 76.6 µs | 8% | 86.6 µs | 0.70 | faster | 143.9 µs | 0.42 | faster |
| vfork_exec_wait | 55.6 µs | 80.7 µs | 9% | 57.8 µs | 0.96 | equal within noise | 99.8 µs | 0.56 | faster |
| posix_spawn_wait | 67.5 µs | 82.1 µs | 5% | 66.7 µs | 1.01 | equal within noise | 121.9 µs | 0.55 | faster |
| thread_create_join | 25.3 µs | 36.0 µs | 8% | 13.6 µs | 1.86 | slower | 29.1 µs | 0.87 | faster |
| mmap_munmap | 519 ns | 571 ns | 2% | 1118 ns | 0.46 | faster | 2812 ns | 0.18 | faster |
| fault_anon | 585 ns | 655 ns | 3% | 770 ns | 0.76 | faster | 1553 ns | 0.38 | faster |
| fault_file | 1179 ns | 1478 ns | 10% | 91 ns | 13 | slower | 188 ns | 6.27 | slower |
| fault_cow | 1483 ns | 2011 ns | 8% | 1295 ns | 1.15 | slower | 2326 ns | 0.64 | faster |
| malloc_free | 76 ns | 83 ns | 2% | 115 ns | 0.66 | faster | 163 ns | 0.47 | faster |
| memcpy_4KB | 101,719 MB/s | 84,814 MB/s | 4% | 101,309 MB/s | 1.00 | equal within noise | 101,259 MB/s | 1.00 | equal within noise |
| memcpy_4MB | 28,197 MB/s | 19,975 MB/s | 14% | 35,387 MB/s | 1.26 | slower | 32,847 MB/s | 1.16 | equal within noise |
| memset_4MB | 66,389 MB/s | 60,427 MB/s | 4% | 84,953 MB/s | 1.28 | slower | 83,191 MB/s | 1.25 | slower |
| create_disk | 12.9 µs | 14.0 µs | 3% | 9092 ns | 1.42 | slower | 29.7 µs | 0.44 | faster |
| unlink_disk | 2912 ns | 3235 ns | 3% | 2609 ns | 1.12 | slower | 9414 ns | 0.31 | faster |
| create_tmpfs | 1325 ns | 1496 ns | 3% | 1448 ns | 0.92 | faster | 4247 ns | 0.31 | faster |
| unlink_tmpfs | 741 ns | 812 ns | 3% | 1164 ns | 0.64 | faster | 3316 ns | 0.22 | faster |
| create_unlink_10k_disk | 951.6 µs | 1099.5 µs | 16% | 726.5 µs | 1.31 | too few samples | 1960.8 µs | 0.49 | too few samples |
| create_unlink_10k_tmpfs | 37.2 µs | 40.3 µs | 4% | 3715 ns | 10 | slower | 9010 ns | 4.13 | slower |
| stat_disk | 1630 ns | 1730 ns | 2% | 379 ns | 4.31 | slower | 1321 ns | 1.23 | slower |
| stat_tmpfs | 500 ns | 560 ns | 3% | 316 ns | 1.58 | slower | 1003 ns | 0.50 | faster |
| readdir_disk | 482 ns | 518 ns | 2% | 78 ns | 6.17 | slower | 195 ns | 2.47 | slower |
| readdir_tmpfs | 645 ns | 668 ns | 2% | 46 ns | 14 | slower | 111 ns | 5.81 | slower |
| read_seq_disk | 8,909 MB/s | 6,205 MB/s | 23% | 17,576 MB/s | 1.97 | slower | 13,366 MB/s | 1.50 | slower |
| write_seq_disk | 376 MB/s | 257 MB/s | 7% | 5,453 MB/s | 15 | slower | 4,056 MB/s | 11 | slower |
| write_seq_fsync_disk | 253 MB/s | 216 MB/s | 5% | 495 MB/s | 1.96 | slower | 440 MB/s | 1.74 | slower |
| read_rand4k_disk | 5,244 MB/s | 4,227 MB/s | 14% | 12,112 MB/s | 2.31 | slower | 5,389 MB/s | 1.03 | equal within noise |
| write_rand4k_disk | 46 MB/s | 44 MB/s | 2% | 5,069 MB/s | 110 | slower | 2,422 MB/s | 53 | slower |
| read_seq_tmpfs | 30,555 MB/s | 20,198 MB/s | 11% | 17,913 MB/s | 0.59 | faster | 13,494 MB/s | 0.44 | faster |
| write_seq_tmpfs | 20,085 MB/s | 14,059 MB/s | 24% | 13,550 MB/s | 0.67 | faster | 8,113 MB/s | 0.40 | faster |
| read_rand4k_tmpfs | 8,538 MB/s | 4,016 MB/s | 20% | 12,287 MB/s | 1.44 | slower | 6,572 MB/s | 0.77 | faster |
| epoll_1 | 897 ns | 1117 ns | 6% | 311 ns | 2.89 | slower | 1014 ns | 0.88 | faster |
| epoll_100 | 1157 ns | 1397 ns | 6% | 318 ns | 3.64 | slower | 1104 ns | 1.05 | equal within noise |
| epoll_10k | failed: only 123 of 10000 descriptors: No file descriptors available |  |  | 717 ns |  | not comparable | 1389 ns |  | not comparable |

ratio: time of the first divided by time of the other, so 2.00 means twice as slow.
myos against linux: 7 equal within noise, 14 faster, 1 not comparable, 25 slower, 1 too few samples
myos against linux-default: 5 equal within noise, 29 faster, 1 not comparable, 12 slower, 1 too few samples
<!-- /kvm -->

### Where MyOS is slower, and why

| What | Against Linux | Reason |
|:---|---:|:---|
| Writing files | 15 times, 110 times for single blocks of 4 KB | On purpose: large writes go to the disk at once, and of small ones at most 2 MB wait, so that a crash costs little. Linux answers from memory and writes later. With `fsync`, where both have to wait for the disk, it is twice |
| 10,000 descriptors in `epoll` | not possible | A process can have 128 |
| Listing a folder | 6 to 14 times | `getdents` returns one entry for each call |
| Folder with 10,000 files in tmpfs | 10 times | Not looked at again since the heap is fast |
| First use of a page of a file | 13 times | Linux maps the page of its cache. MyOS copies it out of the cache, 512 bytes at a time |
| A TCP stream inside the machine | 3 times | One packet of 1,460 bytes at a time, each waits for its answer |
| A system call that does nothing | 3.4 times | All registers are saved, and the way back is `iretq`. Not profiled again since the searches are gone |
| `stat`, `epoll`, threads, reading files | 2 to 4 times | Not looked at yet |

### What was improved

The first measurement and the profiler showed where the time went ([performance_analysis.md](performance_analysis.md)). Each change was measured by itself; the numbers are in the messages of the commits.

| Change | What it does | What it gave |
|:---|:---|:---|
| Kernel log | Waits in a ring and goes out while the processor is idle, 16 characters at a time | Program starts, audit log, intent bus |
| TCP | Accepts the new part of a repeated packet, always answers, keeps to the window of the receiver, holds no lock while sending | A stream inside the machine ends |
| Searches | Free pages, free memory of the kernel, processes and rules for system calls are looked up and not searched | Page faults, switches, threads, system calls |
| Pipes and sockets | Copy whole pieces; a pipe holds 64 KB | 18 to 77 times the throughput |
| Clock | Programs read the time stamp counter themselves; the timer of the local APIC ends sleeps between two ticks | `clock_gettime`, `sleep_1ms` |
| Block cache | Uses free memory and gives it back; files remember where they are on the disk | Reading files, page faults in files |

<!-- changes -->
| Benchmark | Before | After | | Time of Linux = 1 |
|:---|---:|---:|:---|---:|
| tcp_64KB | did not finish | 1,654 MB/s | | 3.06 |
| vfork_exec_wait | 21.1 ms | 55.6 µs | 379 times faster | 0.96 |
| fork_exec_wait | 21.7 ms | 60.9 µs | 355 times faster | 0.70 |
| posix_spawn_wait | 20.9 ms | 67.5 µs | 310 times faster | 1.01 |
| read_rand4k_disk | 28 MB/s | 5,244 MB/s | 188 times faster | 2.31 |
| pipe_1MB | 221 MB/s | 17,038 MB/s | 77 times faster | 0.51 |
| fork_wait | 2378.5 µs | 37.7 µs | 63 times faster | 1.05 |
| unix_64KB | 419 MB/s | 17,300 MB/s | 41 times faster | 0.56 |
| clock_gettime | 528 ns | 21 ns | 25 times faster | 0.89 |
| fault_file | 28.8 µs | 1179 ns | 24 times faster | 13.00 |
| pipe_4KB | 322 MB/s | 5,710 MB/s | 18 times faster | 0.97 |
| read_seq_disk | 530 MB/s | 8,909 MB/s | 17 times faster | 1.97 |
| sleep_1ms | 10.0 ms | 1335.4 µs | 7.5 times faster | 1.19 |
| create_unlink_10k_tmpfs | 276.1 µs | 37.2 µs | 7.4 times faster | 10.02 |
| pipe_1B | 0.73 MB/s | 3.71 MB/s | 5.0 times faster | 1.03 |
| fault_anon | 2730 ns | 585 ns | 4.7 times faster | 0.76 |
| mmap_munmap | 1678 ns | 519 ns | 3.2 times faster | 0.46 |
| fault_cow | 4152 ns | 1483 ns | 2.8 times faster | 1.15 |
| syscall_null | 466 ns | 168 ns | 2.8 times faster | 3.42 |
| readdir_disk | 1321 ns | 482 ns | 2.7 times faster | 6.17 |
| create_tmpfs | 3605 ns | 1325 ns | 2.7 times faster | 0.92 |
| epoll_1 | 2296 ns | 897 ns | 2.6 times faster | 2.89 |
| clock_gettime_syscall | 536 ns | 211 ns | 2.5 times faster | 2.20 |
| epoll_100 | 2636 ns | 1157 ns | 2.3 times faster | 3.64 |
| thread_create_join | 57.4 µs | 25.3 µs | 2.3 times faster | 1.86 |
| switch_futex | 2010 ns | 927 ns | 2.2 times faster | 1.15 |
| stat_disk | 3436 ns | 1630 ns | 2.1 times faster | 4.31 |
| switch_thread | 1918 ns | 1005 ns | 1.9 times faster | 1.05 |
| unix_rtt | 3971 ns | 2083 ns | 1.9 times faster | 0.66 |
| switch_process | 1923 ns | 1020 ns | 1.9 times faster | 0.91 |
| malloc_free | 139 ns | 76 ns | 1.8 times faster | 0.66 |
| stat_tmpfs | 750 ns | 500 ns | 1.5 times faster | 1.58 |
| tcp_rtt | 5294 ns | 3566 ns | 1.5 times faster | 0.60 |
| readdir_tmpfs | 939 ns | 645 ns | 1.5 times faster | 13.90 |
| unlink_disk | 4234 ns | 2912 ns | 1.5 times faster | 1.12 |
| write_rand4k_disk | 33 MB/s | 46 MB/s | 1.4 times faster | 110.21 |
| read_rand4k_tmpfs | 6,220 MB/s | 8,538 MB/s | 1.4 times faster | 1.44 |
| unlink_tmpfs | 989 ns | 741 ns | 1.3 times faster | 0.64 |
| create_disk | 15.7 µs | 12.9 µs | 1.2 times faster | 1.42 |
| read_seq_tmpfs | 26,524 MB/s | 30,555 MB/s | 1.2 times faster | 0.59 |
| memcpy_4KB | 89,724 MB/s | 101,719 MB/s | 1.1 times faster | 1.00 |
| memcpy_4MB | 34,120 MB/s | 28,197 MB/s | **1.21 times slower** | 1.26 |
| memset_4MB | 89,686 MB/s | 66,389 MB/s | **1.35 times slower** | 1.28 |

Equal within noise: create_unlink_10k_disk, write_seq_disk, write_seq_fsync_disk, write_seq_tmpfs.
<!-- /changes -->

What it costs: 0.9 MB more memory at the prompt, and a kernel file of 779 instead of 746 KB. The numbers vary with the PC: a measurement while it was busy is in
[busy-pc](../bench_results/2027-01-01/busy-pc), and writing was measured again with both kernels in turns, [four times](../bench_results/2027-01-01/write-in-turns): equal.

"Before" is the kernel of commit `512d55d`, measured again right after the new one, because the speed of the PC changes from day to day. `memcpy_4MB` and `memset_4MB` run without the kernel; where they differ, it is the PC.

### Errors found on the way

| Error | Found by |
|:---|:---|
| A TCP stream inside the machine stopped for ever when the buffer of the receiver was full, and both ends could wait for each other's lock | The benchmark `tcp_64KB` and the tracer |
| `sleep` could end up to 10 ms early | The tracer |
| A write to a TCP connection was reported as failed, although it had arrived, when the other side answered and closed at once: about one in 70 encrypted connections | The full test suite, one time in many |
| `select` with a timeout returned at once in Linux programs: the kernel read the time with 32-bit fields | The test of the new clock |
| Two processes could take each other apart without end, when a new one got the memory of one that was just ending. That ended the whole system | The tracer's test with everything at once, one time in several hundred |
| Threads that map and unmap memory at the same time could stop the whole system: each had its own idea of where the list of memory areas began | A test that waited for ever; an ordinary program could do it |
| Two threads could clean up the same ended thread, and the second one freed the kernel stack of a new thread that had its place by then. That stopped the whole system, too | The new test for the error above |

Two of the optimizations were wrong at first, too, and were corrected before the numbers on this page were taken: the larger block cache could block one write for 3.9 s, and the
new clock could run 14 to 29 % too slowly if the host was busy while MyOS started.

### Budgets

What the most important numbers may cost on this machine, with room for its slower days. [tools/bench/budget.py](../tools/bench/budget.py) compares a result with [budgets.json](../tools/bench/budgets.json).

<!-- budgets -->
| What | Budget | Measured | |
|:---|---:|---:|:---|
| syscall_null | at most 230 ns | 168 ns | kept |
| clock_gettime | at most 30 ns | 21.3 ns | kept |
| sleep_1ms | at most 1,500,000 ns | 1,335,424 ns | kept |
| switch_process | at most 1,250 ns | 1,020 ns | kept |
| fork_wait | at most 45,000 ns | 37,702 ns | kept |
| fork_exec_wait | at most 75,000 ns | 60,903 ns | kept |
| thread_create_join | at most 32,000 ns | 25,323 ns | kept |
| fault_anon | at most 650 ns | 585 ns | kept |
| fault_file | at most 1,500 ns | 1,179 ns | kept |
| pipe_4KB | at least 4,500 MB/s | 5,710 MB/s | kept |
| unix_64KB | at least 13,000 MB/s | 17,300 MB/s | kept |
| tcp_64KB | at least 1,000 MB/s | 1,654 MB/s | kept |
| read_seq_disk | at least 6,500 MB/s | 8,909 MB/s | kept |
| read_rand4k_disk | at least 3,800 MB/s | 5,244 MB/s | kept |
| write_seq_disk | at least 300 MB/s | 376 MB/s | kept |
| epoll_100 | at most 1,500 ns | 1,157 ns | kept |
| boot of myos | at most 1 s | 0.738 s | kept |
| boot of myos-tiny | at most 0.3 s | 0.21 s | kept |
| RAM at the prompt of myos | at most 18,432 KB | 17,164 KB | kept |
| RAM at the prompt of myos-tiny | at most 768 KB | 728 KB | kept |
| kernel file of myos | at most 820 KB | 779 KB | kept |
| kernel file of myos-tiny | at most 340 KB | 326 KB | kept |
| idle processor use of myos | at most 2 % | 1.9 % | kept |
<!-- /budgets -->

### The whole system

<!-- system -->
| | myos | myos-tiny | linux |
|:---|---:|---:|---:|
| Start of QEMU to the prompt | 0.74 s (0.70 to 0.77) | 0.21 s (0.20 to 0.22) | 0.67 s (0.63 to 0.77) |
| First line of the kernel to the prompt | 0.24 s (0.22 to 0.24) | 0.09 s (0.09 to 0.10) |  |
| Kernel file | 779 KB | 326 KB | 13204 KB (compressed) |
| RAM in use at the prompt | 16.8 MB | 728 KB | 129.2 MB |
| RAM for each sleeping process | 124 KB | not measured | not measured |
| Host processor use while idle | 1.9% | 1.4% | 0.4% |
<!-- /system -->

### Processes, threads, desktop

A normal MyOS is running with its services, which already take part of its 128 places for processes and threads. Linux was stopped at 5,000.

<!-- limits -->
| | MyOS | Linux |
|:---|---:|---:|
| More processes | 114 | 5000 (stopped there) |
| More threads | 113 | 5000 (stopped there) |
| Memory for each forked process that sleeps | 124 KB | 66 KB |
| Memory for each sleeping thread | 68 KB | 25 KB |
| Start of QEMU to the desktop | 2.80 s (2.78 to 3.00) | |
| RAM in use with the desktop | 31.7 MB | |
<!-- /limits -->

### What only MyOS has

"Before" is the first measurement, at commit `a327560`.

<!-- bus -->
| | median | worst | samples | before the improvements |
|:---|---:|---:|---:|---:|
| bus_echo | 78.2 µs | 228.7 µs | 40 | 2.7 ms |
| skill_sys_time | 204.2 µs | 385.4 µs | 40 | 5.2 ms |
| skill_fs_read_1KB | 238.1 µs | 439.6 µs | 40 | 4.7 ms |
| read_1KB_directly | 2009 ns | 2196 ns | 31 | 4247 ns |
| model_status | 113.2 µs | 366.4 µs | 40 | 2.5 ms |
| model_complete_host | 53.3 ms | 100.2 ms | 40 | 57.4 ms |
| agent_create_kill | 2692 ns | 3368 ns | 31 | 1.5 ms |
| agent_create_run_kill | 40.0 µs | 55.9 µs | 31 | 3.7 ms |
| syscall_null_outside | 162 ns | 175 ns | 31 | 427 ns |
| syscall_null_in_agent | 166 ns | 221 ns | 31 | 447 ns |
| open_close_outside | 1743 ns | 1984 ns | 31 | 4063 ns |
| open_close_in_agent | 1799 ns | 1982 ns | 31 | 3896 ns |
| stat_outside | 2031 ns | 2114 ns | 31 | 4123 ns |
| stat_in_agent | 2067 ns | 2568 ns | 31 | 4236 ns |
| audit_append | 966 ns | 1183 ns | 31 | 1.2 ms |
| pipe_byte_no_labels | 497 ns | 559 ns | 31 | 1168 ns |
| pipe_byte_labels | 513 ns | 584 ns | 31 | 1172 ns |
<!-- /bus -->

- `bus_echo` is a call to a skill that answers at once: program, bus, skill, bus, program.
- `model_complete_host` goes to a stand-in for a model on the host that answers at once, through the serial port. It is the cost of the way, without a model.
- `..._outside` and `..._in_agent` are the same calls by an ordinary program and by an agent with rules for files.
- The bus takes at most 50 calls per second from one program, so its calls were timed one by one with pauses.

What this says:

- **The log of the kernel was almost the whole cost.** Each audit entry is also printed to the serial port, and everybody waited for that. Now an entry takes
  about 1 µs and not 1.2 ms, and a call over the bus less than 0.1 ms and not 2.7 ms.
- **Capability checks** cost little: opening or looking up a file takes an agent 0.1 to 0.2 µs longer.
- **Flow control** too: a byte through a pipe takes the same time with and without labels.
- Reading 1 KB through the `fs.read` skill still takes about 100 times as long as reading it directly. That is the price of two more programs and JSON.
- **The way to a model on the host** still takes 54 ms. Most of it is not MyOS: QEMU passes the bytes of the serial port on in small pieces, and TCP on the host holds them
  back for 40 ms. With `nodelay=on` behind the address of `-serial tcp:...` a call took 18 ms before the improvements; that was not measured again.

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
- Both systems wrote exactly the same texts. This table was measured before the improvements above, with a clock in steps of 10 ms, and was not repeated.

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

**These are numbers of the emulator, not of a processor.** They show what somebody without KVM sees. Measured before the improvements, not repeated.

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
- **Time** is the cycle counter of the processor, so that the clocks of the two systems do not matter. The counter runs at a constant rate and both guests read the same one.
- Each benchmark runs in a process of its own. It first looks for a number of rounds that takes about 8 ms, which also warms up the caches, and then takes 31 samples. Slow ones stop after 10 seconds with fewer, and everything ends after 40.
- **Verdict**: "faster" or "slower" only if the 95 % interval of the ratio (bootstrap over the samples) lies more than 5 % away from 1.

### What to keep in mind

- The host is WSL 2, itself a virtual machine. Leaving the guest costs more there than on bare Linux, and MyOS leaves it more often.
- Linux uses FAT32 here because MyOS does. On ext4 it would do better.
- "RAM in use" of Linux contains its start-up file system, which stays in memory in this setup.
- One processor only: MyOS does not use more.
- MyOS reports the memory of its disk cache as free, because it gives it back when a program needs it. `/proc/meminfo` shows it as `Cached`.

### In CI

- **Each pull request**: [tools/bench/ci.sh](../tools/bench/ci.sh) builds the base branch too and measures both kernels in turns on the same machine. The build fails if a key
  number gets worse by more than its tolerance (10 %, or more where a kernel that was only shifted in memory differs more) in [tolerances.json](../tools/bench/tolerances.json), with the friendly end of the 95 % interval.
- **Each night**: all benchmarks against Alpine. The table is in the summary of the run, the samples are an artifact.
