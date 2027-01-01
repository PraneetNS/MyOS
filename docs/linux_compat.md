# Linux x86-64 Syscall Compatibility & Native ABI

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

## Overview

MyOS implements the **Linux x86-64 native syscall ABI** within its monolithic Ring 0 kernel:
- **Invocation instruction**: `syscall` / `sysretq` fast path (alongside legacy `int 0x80`).
- **Register convention**: `RAX` = syscall number, arguments in `RDI`, `RSI`, `RDX`, `R10`, `R8`, `R9`.
- **Return convention**: Result in `RAX`. On error, negative errno (`-errno`) is returned.
- **Thread-Local Storage (TLS)**: Managed per task via `arch_prctl(ARCH_SET_FS, ...)` and saved/restored on context switch.
- **MyOS-Specific Syscalls**: Mapped cleanly in a reserved range starting at syscall number **1000** (`libmyos/include/myos_syscalls.h`).
- **Monolithic Architecture**: The kernel is a monolithic OS kernel; all syscall handlers execute in Ring 0 with hardware stack guard protection. Unknown syscalls log once per (process, nr) to serial and return `-ENOSYS` cleanly without panicking.

## Full Linux 6.1 LTS x86-64 Syscall Coverage

Coverage evaluated against the full **Linux 6.1 LTS (x86-64)** syscall table (syscalls 0 through 450, total 451 syscalls):

| Category | Count | Percentage | Description |
|---|---|---|---|
| **Total Linux 6.1 Syscalls** | **451** | **100.0%** | Full Linux 6.1 x86-64 table (`sys_call_table`, 0..450) |
| **Implemented / Stubbed** | **177** | **39.2%** | Native Linux semantics or conformant stubs (including Stage B epoll/eventfd/timerfd/signalfd/flock/ppoll/pselect6/dup3/accept4/pipe2) |
| **Unimplemented (`-ENOSYS`)** | **274** | **60.8%** | Clean `-ENOSYS` return with rate-limited serial audit logging |
| **MyOS-Specific Syscalls (1000+)** | **24** | — | Ring 0 agent capability, intent bus, audit, and model extensions (total **201** policy-classified dispatch entries in `src/syscall_table.c`, audited 0 gaps by `tools/syscall_policy_audit.py`) |

> [!NOTE]
> **Honest Labeling Note**: MyOS does *not* implement the full Linux kernel (which spans over 450 syscalls including namespaces, cgroups, bpf, io_uring, and kvm). Instead, MyOS implements **177 Linux x86-64 syscalls (39.2% of Linux 6.1)**. This subset covers static and dynamic musl libc (`ld-musl-x86_64.so.1` + `dlopen`), BusyBox 1.36.1 (static & dynamic), Lua 5.4.6, MicroPython 3.4.0, Tiny C Compiler (TCC), POSIX threads (`clone`/`futex`), and full `epoll` event loops.

---

## Supported Software Suites (Verified Passing in Sessions 23–26)

| Software | Variant / Version | Status | Notes |
|---|---|---|---|
| **Musl Libc** | Static & Dynamic (`ld-musl-x86_64.so.1`) | **PASS** | `PT_INTERP`, PIE + ASLR, `dlopen`/`dlsym`, `GNU_RELRO` + `BIND_NOW`, `pthreads`/`futex`, `epoll`/`eventfd`/`timerfd`/`signalfd` |
| **CPython** | 3.12.8 (static musl + threading + builtin `zlib`/`sqlite3`) | **PASS** | On-disk: `/bin/python3` (`9.6M`), `/usr/lib/python312.zip` (`2.3M`), `/usr/lib/python3.12` (`5.5M`). Curated stdlib suite in MyOS: **1400 PASS / 31 FAIL+ERR / 107 SKIP** of 1538 (see 3-way diff below); runs inside `standard` & `no-network` agent sandboxes |
| **Go** | 1.23.6 (`CGO_ENABLED=0 linux/amd64`) | **PASS** | `/bin/gotest.elf` (`5.4M`): goroutines, channels, `sync.Mutex`, `time.Sleep`/tickers, `os/exec`, `/proc/self/exe`, `net/http` loopback (`GO_ALL_TESTS_PASSED`) |
| **Rust** | 1.83.0 (`x86_64-unknown-linux-musl`) | **PASS** | `/bin/rusttest.elf` (`602.3K`): `std::thread`, `mpsc`, `std::fs`, `std::process::Command`, `std::net` TCP loopback echo (`RUST_ALL_TESTS_PASSED`) |
| **BusyBox** | 1.36.1 (static & dynamic musl) | **PASS** | In-MyOS VM upstream testsuite (`busybox ash ./runtest`): **892 PASS, 39 FAIL, 4 SKIPPED, 1 UNTESTED** (of 936); host Linux baseline with same binary: 912 PASS, 19 FAIL, 4 SKIPPED, 1 UNTESTED (see breakdown below) |
| **Git** | 2.47.1 (static musl, `ETC_GITCONFIG=/etc/gitconfig`) | **PASS** | `/bin/git` (`3.8M`): `init`, `add`, `commit`, `branch`, `checkout`, `diff`, `log` on FAT16 & tmpfs |
| **GNU Make & TCC** | Make 4.4.1 (`323.6K`) + TCC 0.9.28rc (`401.9K`) | **PASS** | **Self-hosting stage 2**: builds multi-file C projects on FAT16 and rebuilds TCC itself (`/tmp/tcc2.elf`, `ONE_SOURCE=1`) inside MyOS from `/usr/src/tcc` (`1.5M`), then compiles & runs `/home/cproj` (`CPROJ_MAKE_TCC_OK val=42`) |
| **SQLite3 & jq** | SQLite 3.47.2 (`1.8M`) + jq 1.7.1 (`969.6K`) | **PASS** | CLI + CPython `sqlite3` module with `fcntl` byte-range locks and stable FAT16 directory-slot inodes; streaming JSON transforms |
| **Lua & MicroPython** | Lua 5.4.6 + MicroPython 3.4.0 | **PASS** | Fast minimal interpreters (`/bin/lua`, `/bin/python`, Session 23) |

---

## Dynamic Linking (`PT_INTERP` & musl `ld.so`)

MyOS supports native ELF64 dynamic linking via `PT_INTERP` (verified with `/lib/ld-musl-x86_64.so.1`, `/bin/hello_dyn`, `/bin/busybox_dyn`, and `dlopen` of `/lib/libhello.so`):

### Supported
- **Dual-image `execve()` loader**: Header-only (16 KB) inspection of the main executable (`ET_EXEC` or `ET_DYN` PIE) and its `PT_INTERP` interpreter (`ET_DYN`), demand-paged into separate ASLR virtual regions (`AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_BASE`, `AT_ENTRY`, `AT_PAGESZ`, `AT_RANDOM`, `AT_SECURE`).
- **Runtime `dlopen` / `dlsym` / `dlclose`**: Shared library loading with `mmap(MAP_PRIVATE | MAP_FIXED)` file-backed VMAs and `mprotect` relocation hardening.
- **`GNU_RELRO` + `BIND_NOW` enforcement**: `mprotect(..., PROT_READ)` updates both VMA permissions and hardware x86-64 PTEs (`~PAGE_RW` + `invlpg`); post-relocation GOT writes fault with `SIGSEGV`.
- **Sandbox enforcement inside agents**: `PT_INTERP` requires `CAP_EXEC`; `dlopen` requires `CAP_FS_READ` + `CAP_EXEC` (`mmap_exec`); `LD_PRELOAD` and `LD_LIBRARY_PATH` are stripped in `execve` + `AT_SECURE=1`; W^X denies `PROT_WRITE | PROT_EXEC` (`-EACCES` + audit).
- **Malformed ELF rejection**: Truncated interpreter, huge `PT_LOAD`, invalid/non-absolute `PT_INTERP`, overlapping `PT_LOAD`, self-pointing interpreter, and `PT_INTERP` loops (`A -> B -> A`) are cleanly rejected with `-ENOEXEC`/`-ENOENT`.

### Not Supported (Yet)
- **glibc `ld-linux-x86-64.so.2`** (only musl `ld-musl-x86_64.so.1` is shipped and verified).
- **Shared library page deduplication across processes** (private file mappings demand-page per process through the block cache; a unified page cache is planned).
- **`MAP_SHARED` writable file mappings on FAT** (supported on `tmpfs` and MyFS, returns `-ENODEV` on FAT).
- **Thread-local dynamic `TLSGD` across `dlopen`** beyond musl's static/initial-exec TLS model (basic `dlopen` works; exotic `dlmopen` namespaces are unsupported).

---

## Event-Loop & Stage B Multiplexing Syscalls

| Syscall # | Name | Verified Semantics |
|---|---|---|
| 73 | `flock` | Per-vnode advisory `LOCK_SH`, `LOCK_EX`, `LOCK_UN`, `LOCK_NB`, upgrade/downgrade, automatic release on close/exit/SIGKILL |
| 213 / 291 | `epoll_create` / `epoll_create1` | `EPOLL_CLOEXEC`, level-triggered, `EPOLLET`, `EPOLLONESHOT`, `EPOLLEXCLUSIVE` (supported on `EPOLL_CTL_ADD` for non-epoll targets; `EPOLL_CTL_MOD` / `EPOLLONESHOT` / nested epoll rejected with `-EINVAL`), nested epoll with `-ELOOP` cycle detection |
| 232 / 281 | `epoll_wait` / `epoll_pwait` | Works across pipes, AF_UNIX, AF_INET TCP loopback, PTYs/TTYs, `eventfd`, `timerfd`, `signalfd`, and nested epoll; `epoll_pwait` atomically swaps/restores signal mask |
| 233 | `epoll_ctl` | `ADD` / `MOD` / `DEL`, `-EBADF` on closed fd, `-EINVAL` on self-watch, `-ELOOP` on cycle, per-agent `max_epoll_watches` (`-ENOSPC`) |
| 282 / 289 | `signalfd` / `signalfd4` | `SFD_NONBLOCK`, `SFD_CLOEXEC`, delivers blocked signals as `struct signalfd_siginfo`, epoll-ready |
| 283 / 286 / 287 | `timerfd_create` / `settime` / `gettime` | `CLOCK_MONOTONIC` / `CLOCK_REALTIME`, one-shot + periodic interval, `TFD_TIMER_ABSTIME`, `TFD_NONBLOCK` / `TFD_CLOEXEC`, clean disarm on close/kill |
| 284 / 290 | `eventfd` / `eventfd2` | 64-bit counter + `EFD_SEMAPHORE`, `EFD_NONBLOCK`, `EFD_CLOEXEC`, epoll-ready |
| 270 / 271 | `pselect6` / `ppoll` | Atomic signal mask swap/restore + `timespec` timeout |
| 288 | `accept4` | `SOCK_NONBLOCK` / `SOCK_CLOEXEC` on AF_UNIX and AF_INET TCP |
| 292 | `dup3` | Atomic `O_CLOEXEC`, rejects `oldfd == newfd` with `-EINVAL` |
| 293 | `pipe2` | `O_NONBLOCK` / `O_CLOEXEC` |

### Stage C Real Software Ecosystem (CPython 3.12.8, Go, Rust, Dev Tools)

Stage C artifacts are built reproducibly with SHA-256-verified upstream sources by [`tools/toolchain/build_stagec.sh`](../tools/toolchain/build_stagec.sh) and packaged onto a **256 MB FAT16** default disk image (`tools/build_disk.sh`). Because Stage C tools target full POSIX runtimes inside up to `512 MB` guest RAM, boot QEMU with `-m 512` when exercising CPython 3.12 or Go/Rust workloads alongside desktop daemons.

#### CPython 3.12.8 Curated Subset: MyOS VM vs. Host Linux (Same `python3.elf` Binary)
Executed via `/bin/python3 /usr/lib/python3.12/run_cpython_subset.py` inside MyOS (`1538` total tests: **1400 PASS, 31 FAIL/ERR, 107 SKIP**):

| Module(s) | Host Linux (`PASS / FAIL+ERR / SKIP`) | MyOS VM (`PASS / FAIL+ERR / SKIP`) | Triage of Differences |
|---|---:|---:|---|
| `test_json.*` (6 modules) | `85 / 0 / 1` | `85 / 0 / 1` | Exact host match |
| `test_re` | `160 / 2 / 2` | `160 / 2 / 2` | Exact host match (`locale` tests fail in musl-C locale on both) |
| `test_math` | `77 / 0 / 2` | `77 / 0 / 2` | Exact host match |
| `test_struct` | `37 / 0 / 1` | `37 / 0 / 1` | Exact host match |
| `test_hashlib` | `63 / 0 / 15` | `63 / 0 / 15` | Exact host match |
| `test_itertools` | `131 / 0 / 9` | `131 / 0 / 9` | Exact host match |
| `test_collections` | `114 / 0 / 0` | `114 / 0 / 0` | Exact host match |
| `test_threading` | `197 / 7 / 4` | `197 / 7 / 4` | Exact host match (7 `SubinterpThreadingTests` / `_testcapi` absent in static build on both) |
| `test_socket.{BasicTCPTest,TCPCloserTest}` | `9 / 2 / 0` | `9 / 2 / 0` | Exact host match (`testShutdown_overflow` requires `_testcapi`) |
| `test_sqlite3.{test_types,test_backup,test_factory}` | `85 / 0 / 2` | `85 / 0 / 2` | Exact host match |
| `test_tempfile` | `108 / 0 / 8` | `106 / 0 / 10` | 2 additional symlink tests skipped cleanly on root FAT16 |
| `test_subprocess` | `291 / 3 / 47` (host py) | `283 / 11 / 47` | MyOS-only limits: `F_GETPIPE_SZ`/`F_SETPIPE_SZ` (`EINVAL`, 4 errs), non-seekable stdio stream (`3 errs`), root FAT16 `umask` (`1 fail`), `setuid(65534)` single-user kernel (`2 fails`), `test_getoutput` (`1 fail`) |
| `test_os.{File,StatAttribute,Environ,Makedir,Blocking}Tests` | `56 / 1 / 9` | `51 / 1 / 14` | Root FAT16 lacks sparse-file/mode/link attributes (`5` extra skips; `test_mode` fails `umask` identically to root host) |
| `test_os.WalkTests` | `10 / 0 / 0` | `2 / 8 / 0` | Runs in CWD `/` (FAT16): no `mkfifo` (`2 errs`), no FAT16 symlinks/`chmod 0` (`6 fails`) |

**Kernel Fixes Landed for Stage C Compatibility**:
- **Signal `ucontext_t` + FPU restore** (`SA_SIGINFO` `uc_mcontext`, `SIGSEGV`/`SIGILL`/`SIGFPE` `si_addr` for Go runtime & stack growth).
- **COW-safe futex keying**: Private/anonymous futexes keyed by `(pml4, uaddr)` across COW `fork()`, eliminating lost wakeups under Go/pthreads (`gotest.elf all` 10/10 pass).
- **Stable FAT16 inodes**: `st_ino`/`d_ino` derived from directory entry slot instead of mutable `first_cluster` (SQLite read/write + CPython `sqlite3`).
- **`CLONE_VM` `posix_spawn`**, **`fcntl` byte-range locks** (`F_GETLK`/`F_SETLK`/`F_SETLKW`), **`FIONBIO`** (`O_NONBLOCK_LINUX` sync), **`SO_ACCEPTCONN`/`SO_PROTOCOL`/`SO_DOMAIN`**, **`-ENOTDIR`** on non-directory parent lookups, **non-zero `fat16_truncate`**, **`execve` slash resolution**, and **slot-indexed `/proc/<pid>/fd` + multi-entry `getdents64`**.
- **Clean `-ENOSYS` handling**: Unimplemented syscalls occasionally probed by Stage C runtimes (`mremap` nr 25, `waitid` nr 247, `pidfd_open` nr 434) safely return `-ENOSYS` and trigger standard CPython/Go fallbacks without errors.

#### Go 1.23.6 Timer Resolution (`gotest.elf timer`), before precise sleeps
**Older measurement**, when timeouts ended only with a 10 ms tick. Today's behavior is described below the table.

Measured directly inside MyOS (`CLOCK_MONOTONIC` TSC-backed reads paired with 10ms PIT wakeup ticks):

| Requested Sleep | Measured Sleep (`gotest.elf timer`) | Error / Notes |
|---:|---:|---|
| `1ms` | `10ms` | `+9.00ms` (ceiling to 1 PIT tick) |
| `2ms` | `10ms` | `+8.00ms` |
| `5ms` | `10ms` | `+5.00ms` |
| `10ms` | `10ms` | `0.00ms` |
| `15ms` | `20ms` | `+5.00ms` (ceiling to 2 PIT ticks) |
| `25ms` | `30ms` | `+5.00ms` |
| `50ms` | `50ms` | `0.00ms` |
| `5x10ms Ticker` | `50ms` | Exact `50ms` (`GO_TICKER_5X10MS`) |

Timeouts of `nanosleep`, `clock_nanosleep`, `futex`, `poll`, `select` and `epoll_wait` are kept in nanoseconds and end through the timer of the local APIC, never early and usually less than 0.2 ms late. `timerfd` and `alarm` still work in steps of 10 ms, and so does everything on a machine without a steady time stamp counter or without a local APIC. `clock_gettime`, `gettimeofday` and `time` need no system call: programs find a small library through `AT_SYSINFO_EHDR` (`__vdso_clock_gettime` and others, version `LINUX_2.6`), which reads the clock from a shared page.

#### Disk image and FAT limits
- The default `disk.img` is a sparse **4 GB FAT32** volume (`MYOS_FS=fat16` builds a 256 MB FAT16 one). Files can have up to 4 GB; long filenames up to 255 bytes are supported, while POSIX symlinks/FIFOs/hardlinks and per-file Unix mode/uid ownership exist on `tmpfs` (`/run`, `/dev/shm`) and ext2 rather than on the FAT root (`/`, and so `/tmp`).

---

## Syscalls Exercised by Shipped Binaries

During regression test suite execution (Session 23, `musltest.elf`, `busybox`, `lua`, `python` (MicroPython), `tcc`, `stacktest`, `leaktest`, `sysfuzz`), the following Linux syscalls are exercised:

| Syscall # | Name | Exercising Component | Verified Behavior |
|---|---|---|---|
| 0 | `read` | Stdio, BusyBox, Lua, MicroPython, TCC | VFS read from disk, pipe, socket, TTY |
| 1 | `write` | Stdio, Console, TTY | Output formatting and pipe writes |
| 2 | `open` | Musl stdio, BusyBox, TCC | Opening files and directories |
| 3 | `close` | Musl libc, all binaries | Releasing file descriptors |
| 4 | `stat` | Musl libc, BusyBox stat | Retrieving file metadata |
| 5 | `fstat` | Musl libc, TCC, BusyBox | Retrieving open file descriptor stat |
| 6 | `lstat` | Musl libc, BusyBox ln/ls | Retrieving symlink stat without dereferencing |
| 7 | `poll` | BusyBox, IPC | Polling file descriptor status |
| 8 | `lseek` | Musl libc, TCC, BusyBox | Seeking in files |
| 9 | `mmap` | Musl allocator, ELF loader | Anonymous memory allocation and ASLR |
| 10 | `mprotect` | Musl libc, Security model | Page permission hardening (R/W/NX) |
| 11 | `munmap` | Musl allocator | Returning mapped memory |
| 12 | `brk` | Musl/Newlib malloc | Process heap base expansion |
| 13 | `rt_sigaction` | Musl signal subsystem | Signal handler registration |
| 14 | `rt_sigprocmask` | Musl libc | Signal mask management |
| 15 | `rt_sigreturn` | Signal trampoline | Restoring CPU context after signal delivery |
| 16 | `ioctl` | TTY, DevFS | Terminal window size & modes |
| 17 | `pread64` | Musl libc, bcache | Positional file read |
| 18 | `pwrite64` | Musl libc | Positional file write |
| 19 | `readv` | Musl stdio | Vectored buffer reads |
| 20 | `writev` | Musl stdio | Vectored buffer writes |
| 21 | `access` | BusyBox, TCC | File existence and permission checking |
| 22 | `pipe` | Musl libc, BusyBox sh | Creating IPC pipes |
| 23 | `select` | Musl libc | Multiplexed I/O |
| 24 | `sched_yield` | Musl libc | Relinquishing CPU time |
| 32 | `dup` | BusyBox sh | Duplicating file descriptors |
| 33 | `dup2` | BusyBox sh | Redirection (`>`, `<`) |
| 35 | `nanosleep` | BusyBox sleep | PIT/RTC backed high-resolution sleep |
| 39 | `getpid` | Musl libc, all binaries | Process identification |
| 41 | `socket` | Net stack, Musl | AF_UNIX and AF_INET socket creation |
| 42 | `connect` | Intent bus, Net stack | Connecting to UNIX/INET endpoints |
| 43 | `accept` | Net stack | Accepting socket connections |
| 44 | `sendto` | Net stack | UDP / UNIX datagram transmission |
| 45 | `recvfrom` | Net stack | UDP / UNIX datagram reception |
| 56 | `clone` | Musl pthread/fork | Process creation |
| 57 | `fork` | Musl libc, BusyBox sh | Process forking |
| 59 | `execve` | Musl libc, BusyBox sh | Executing ELF64 and #! scripts |
| 60 | `exit` | Musl libc | Task termination |
| 61 | `wait4` | Musl libc, BusyBox sh | Child process reaping |
| 63 | `uname` | BusyBox uname | Returning `MyOS 6.1.0-myos #1 UP PREEMPT <build-date> x86_64` (honest single-CPU reporting; no `SMP` or `PREEMPT_DYNAMIC`) |
| 72 | `fcntl` | Musl libc, BusyBox | File descriptor flags (F_GETFL, F_SETFL, FD_CLOEXEC) |
| 74 | `fsync` | Musl libc, BusyBox | Flushing buffer cache to block device |
| 76 | `truncate` | Musl libc, sysfuzz | File truncation |
| 77 | `ftruncate` | Musl libc | Open file truncation |
| 79 | `getcwd` | Musl libc, BusyBox pwd | Current working directory query |
| 80 | `chdir` | Musl libc, BusyBox cd | Changing current directory |
| 83 | `mkdir` | Musl libc, BusyBox mkdir | Directory creation |
| 84 | `rmdir` | Musl libc, BusyBox rmdir | Directory removal |
| 87 | `unlink` | Musl libc, BusyBox rm | File unlinking |
| 88 | `symlink` | Musl libc, BusyBox ln -s | Symbolic link creation |
| 89 | `readlink` | Musl libc, BusyBox readlink | Reading symlink target |
| 90 | `chmod` | Musl libc, BusyBox chmod | File mode attribute modification |
| 95 | `umask` | Musl libc, BusyBox | File mode creation mask |
| 96 | `gettimeofday` | libmyos | Time of day. **Not the layout of Linux**: two 32-bit numbers, for programs linked with libmyos. Linux programs use `clock_gettime` or the library of the kernel, which has the right layout |
| 97 | `getrlimit` | Musl libc | Resource limits query |
| 99 | `sysinfo` | Musl libc, BusyBox | System statistics query |
| 102 | `getuid` | Musl libc | User ID (0 / root) |
| 104 | `getgid` | Musl libc | Group ID (0 / root) |
| 107 | `geteuid` | Musl libc | Effective user ID |
| 108 | `getegid` | Musl libc | Effective group ID |
| 109 | `setpgid` | Musl libc, BusyBox sh | Process group management |
| 110 | `getppid` | Musl libc | Parent process ID |
| 158 | `arch_prctl` | Musl libc runtime | Setting FS base (`ARCH_SET_FS`) for TLS |
| 160 | `setrlimit` | Musl libc | Resource limits modification |
| 186 | `gettid` | Musl libc | Thread ID |
| 200 | `tkill` | Musl libc | Target thread signalling |
| 202 | `futex` | Musl libc, POSIX threads | Fast user mutex synchronization (WAIT, WAKE, WAIT_BITSET, WAKE_BITSET, REQUEUE, CMP_REQUEUE) |
| 217 | `getdents64` | Musl opendir/readdir | Directory entry enumeration |
| 218 | `set_tid_address`| Musl libc initialization | Clear child TID on thread exit |
| 228 | `clock_gettime` | Musl libc, MicroPython | Monotonic and real-time clock |
| 231 | `exit_group` | Musl libc `exit()` | Terminating thread group |
| 234 | `tgkill` | Musl libc | Thread group signalling |
| 257 | `openat` | Musl libc, BusyBox | Directory file descriptor relative open |
| 258 | `mkdirat` | Musl libc | Directory relative mkdir |
| 262 | `newfstatat` | Musl libc stat | Directory relative file stat |
| 263 | `unlinkat` | Musl libc | Directory relative file unlink |
| 264 | `renameat` | Musl libc | Directory relative file rename |
| 267 | `readlinkat` | Musl libc | Directory relative readlink |
| 269 | `faccessat` | Musl libc | Directory relative access check |
| 273 | `set_robust_list`| Musl libc, POSIX threads | Robust futex list pointer registration |
| 274 | `get_robust_list`| Musl libc, POSIX threads | Robust futex list pointer retrieval |
| 280 | `utimensat` | Musl libc, BusyBox touch | Times with nanoseconds on MyFS; accepted without effect elsewhere |
| 188-199 | `setxattr` ... `fremovexattr` | `setfattr`, `getfattr` | Attributes on MyFS, `EOPNOTSUPP` elsewhere. Agents may set only `user.` names |
| 293 | `pipe2` | Musl libc | Pipe with O_CLOEXEC / O_NONBLOCK |
| 302 | `prlimit64` | Musl libc | 64-bit resource limit control |
| 318 | `getrandom` | Musl libc, CSPRNG | Kernel CSPRNG random bytes |
| 332 | `statx` | Musl libc (stub) | Extended file metadata |

---

## Futex Subsystem & Timer Granularity

### Architecture & Supported Operations
MyOS implements a 64-bucket hashed waitqueue futex subsystem supporting:
- `FUTEX_WAIT` / `FUTEX_WAIT_BITSET`: Suspends caller if `*uaddr == val` until waken or timeout. Supports both relative `struct timespec` and absolute timestamps with `FUTEX_CLOCK_REALTIME`.
- `FUTEX_WAKE` / `FUTEX_WAKE_BITSET`: Wakes up to `val` waiters matching the 32-bit bitset mask.
- `FUTEX_REQUEUE` / `FUTEX_CMP_REQUEUE`: Atomically checks `*uaddr == val3`, wakes up to `val` waiters, and moves remaining waiters to secondary queue `uaddr2` (essential for POSIX condition variable broadcast without thundering herd).
- `set_robust_list` / `get_robust_list`: Registers the per-thread robust futex head. Upon unexpected thread termination (crash, SIGKILL, or `exit_group`), the kernel walks the robust list, marks the held futex words with `FUTEX_OWNER_DIED`, and wakes pending waiters with `futex_wake_all`.

### Timeout Granularity (100Hz = 10ms)
- **Clock Resolution**: The underlying kernel scheduler runs on the PIT timer configured at 100Hz (1 tick = 10 milliseconds).
- **Timeout Conversions**:
  $$\text{ticks} = \text{tv\_sec} \times 100 + \left\lceil\frac{\text{tv\_nsec}}{10,000,000}\right\rceil$$
- **Impact on Runtimes**:
  - `pthread_cond_timedwait`: Any sub-10ms timeout requested by userland will round up to a minimum of 1 tick (10ms). Deadlines are guaranteed to not fire early, but may experience up to 10ms jitter.
  - **Go Runtime (`time.Sleep` / channel timeouts)**: Go's timer wheel uses nanotime readings from `clock_gettime(CLOCK_MONOTONIC)` which reads hardware TSC cycles and is nanosecond-accurate. However, when Go blocks in the kernel via `futex(..., timeout)`, wakeups occur on 10ms tick boundaries unless woken by an explicit waker thread.
  ### Honest Single-CPU (`UP`) Topology & Build Metadata
- **`uname` / `/proc/version`**: Reports `MyOS myos 6.1.0-myos #1 UP PREEMPT <build-date> <build-time> x86_64` from kernel `SYS_UNAME` (both Newlib `libmyos` `uname()` and musl/BusyBox invoke `SYS_UNAME`; legacy hardcoded `"Stage 17"` / `"1.0.0"` strings were removed). `/proc/version` reports the actual compiler that built the kernel via `MYOS_COMPILER_NAME` and `__VERSION__` (`x86_64-elf-gcc 13.2.0`) alongside the real compile timestamp (`__DATE__ " " __TIME__`). Because GNU Make defines implicit `CC=cc`, `AS=as`, `LD=ld` defaults, `Makefile` explicitly checks `$(origin CC/AS/LD) == default` rather than `?=`, preventing silent fallback to the host `gcc`. Never claims `SMP` or `PREEMPT_DYNAMIC`.
- **`/proc/cpuinfo` & `/proc/stat`**: Reports a single logical processor (`processor : 0`, `cpu cores : 1`, `siblings : 1`, `apicid : 0`) and single-CPU `cpu0` counter row.
- **`sched_getaffinity` / `sched_setaffinity`**: Enforces single-CPU affinity mask (`0x1` / CPU 0 only) and enforces `agent_id` visibility isolation across processes.

---

## MyOS-Specific Syscalls (1000+)

MyOS defines custom extensions for agent sandboxing, semantic memory, intent bus, and audit hash chains in the reserved range starting at 1000:

| Number | Name | Description |
|---|---|---|
| 1000 | `SYS_TICKS` | Returns system timer tick count |
| 1001 | `SYS_FREE_FRAMES` | Returns number of free physical memory frames |
| 1002 | `SYS_AGENT_CREATE` | Allocates new agent sandbox with capability bitmask & resource budgets |
| 1003 | `SYS_AGENT_ATTACH` | Attaches current process to an existing sandboxed agent |
| 1004 | `SYS_AGENT_KILL` | Immediately halts and cleans up all processes in an agent sandbox |
| 1005 | `SYS_AGENT_SUSPEND` | Freezes all threads belonging to an agent |
| 1006 | `SYS_AGENT_RESUME` | Unfreezes suspended agent threads |
| 1007 | `SYS_AGENT_INFO` | Retrieves runtime CPU/memory/token usage for an agent |
| 1008 | `SYS_SOCK_PEERINFO` | Queries peer PID and agent ID on AF_UNIX connection |
| 1009 | `SYS_BUS_DAEMON_REGISTER` | Registers the system Intent Bus daemon (`intentd`) |
| 1010 | `SYS_AUDIT_APPEND` | Appends entry to SHA-256 tamper-evident kernel audit log |
| 1011 | `SYS_AGENT_CHARGE_TOKENS` | Atomically deducts LLM tokens from agent budget |
| 1012 | `SYS_AGENT_TOKENS_LEFT` | Queries remaining LLM token allocation |
| 1013 | `SYS_MODEL_DAEMON_REGISTER` | Registers the system Model daemon (`modeld`) |
| 1014 | `SYS_AGENT_KILLSWITCH_STATE` | Queries hardware/emergency killswitch status |
| 1015 | `SYS_AGENT_CHARGE_NET` | Deducts outbound network bytes from agent budget |
| 1016 | `SYS_AGENT_NET_LEFT` | Queries remaining network byte budget |
| 1017 | `SYS_NET_DAEMON_REGISTER` | Registers the system Network Gateway daemon (`netd`) |
| 1018 | `SYS_TEST_HARDENING` | Triggers test-only SMEP/SMAP/fault validation |
| 1019 | `SYS_FLOW_QUERY` | Reads the information-flow labels of a descriptor or of the caller |
| 1022 | `SYS_FLOW_ADD` | Adds information-flow labels to the caller |
| 1020 | `SYS_TCGETATTR` | Legacy terminal configuration get |
| 1021 | `SYS_TCSETATTR` | Legacy terminal configuration set |
| 1099 | `SYS_TEST_KSTACK_OVERFLOW` | Triggers infinite recursion to verify kernel stack guard page fault |

---

## Known Test Failures (BusyBox 1.36.1 Upstream Testsuite: MyOS VM vs Host Linux)

Measured for v0.10.0. Since then `mount(2)` and image files as disks work, so two of these may pass now; the suite was not run again.

Evaluated by running the complete upstream BusyBox 1.36.1 testsuite (`bindir=/run/bb /run/bb/busybox ash ./runtest`, 936 total test cases) **inside the MyOS VM** (`MyOS myos 6.1.0-myos`, `virtio-blk` + `virtio-net`) AND natively on **host Linux** with the exact same `userland/busybox.elf` binary:

| Environment | PASS | FAIL | SKIPPED | UNTESTED | Total |
|---|---:|---:|---:|---:|---:|
| **MyOS VM (`busybox ash ./runtest`)** | **892** | **39** | **4** | **1** | **936** |
| **Host Linux baseline (same binary, `busybox ash`)** | **912** | **19** | **4** | **1** | **936** |

> [!NOTE]
> **Why earlier reports showed `925 PASS / 6 FAIL / 4 SKIPPED`**: That earlier count was produced on host Linux with a `dev`-enabled root filesystem (where the 12 `mdev` tests and `pidof this` under `/bin/sh` passed), **not** inside the MyOS VM. The numbers above replace all prior counts with the true in-MyOS VM run and same-binary host baseline.

### 3-Way Diff Breakdown (39 MyOS Failures)
1. **Fail on BOTH Host Linux & MyOS (19 tests — upstream BusyBox 1.36.1 / musl / `nodev` sandbox)**:
   - `cpio lists hardlinks` (upstream BusyBox `get_header_cpio.c` `TODO: this breaks cpio -t`)
   - `date-timezone` (musl `strptime` `%z` does not accept `Z`)
   - `mdev` (12 tests: `add /block/sda`, `stops on first rule`, `does not stop on dash-rule`, `$ENVVAR=regex match`, `>bar/baz`, `>bar/`, `=bar/baz/fname`, `regexp substring match + replace`, `command`, `move and command`, `#maj,min`, `move rule does not delete node`)
   - `mount -o remount,mand` (Linux 5.15+ removed `MS_MANDLOCK`)
   - `pidof this` (running under `busybox ash` sets `comm` to `busybox`, not `pidof.tests`)
   - `sed embedded NUL`, `sed NUL in command`, `sed nonexistent label` (upstream `SKIP_KNOWN_BUGS`)
2. **Pass on Host / Fail in MyOS — Unsupported-by-Design (14 tests)**:
   - `diff of dir and fifo`, `diff of file and fifo`, `diff -rN does not read non-regular files` (3): named FIFOs (`mkfifo`) not implemented.
   - `makedevs -d ../makedevs.device_table.txt .`, `mdev deletes /block/sda` (2): runtime `mknod` device-node creation and `sysfs` not supported.
   - `mount bind+rshared`, `mount RO loop` (2): runtime `mount(2)` and loop devices not supported.
   - `cp-does-not-copy-unreadable-file` (1): single-user root-only (UID 0) kernel bypasses mode `0000` read bits.
   - `taskset (set_aff, needs CAP_SYS_NICE)` (1): single-CPU UP kernel (only CPU 0 exists).
   - `hostname-d-works` (1): no `/etc/hosts` DNS domain search in minimal libc.
   - `wget--O-overrides--P`, `wget-handles-empty-path`, `wget-retrieves-google-index`, `wget-supports--P` (4): isolated test VM has no external internet/HTTP test fixture.
3. **Pass on Host / Fail in MyOS — Remaining Kernel/Env Gaps (6 tests, triaged)**:
   - `awk "cmd" | getline` (`popen` shell pipe edge case), `date-works-1` (hardcodes host GNU `/bin/date`), `cpio -p with absolute paths` (absolute root extraction onto FAT16), `pidof (exit with success)` (`/proc/<pid>/exe` resolves to `busybox`), `unzip (subdir only)`, and `xargs argument line too long` (Linux `ARG_MAX` > MyOS 96 KB `EXEC_POOL_SIZE`).
   - *Note*: 9 real MyOS kernel bugs uncovered during this testsuite run (`mkdir("/")`, mount-point `mkdir`, `tmpfs` parent vnode refcount leak, `tmpfs` `readdir` deletion-skip cookie bug, `tmpfs` hard links/`chmod`/rename-loop, `SYS_EXEC` arg/env limits, re-entrant `kmutex_lock`, `g_irq_nesting` across `switch_task`, and context-switch `cli` race) were fixed, raising MyOS from 612 (timeout) to **892/936 PASS** with zero panics.

---

## v0.10.0 Additions (FAT32, AVX2/XSAVE, C++17, `llama.cpp`, OpenSSL 3.4.0)
- **FAT32 & 64-bit File Offsets**: Unified FAT16 + FAT32 driver (`src/fat16.c`) with BPB32, root-dir cluster chains, `FSInfo`, 4 KB–64 KB clusters, 64-bit `vfs_lseek`/`SYS_LSEEK`, files up to `4 GB - 1`, and streaming DMA bypass in `bcache` (1 GiB sequential read: **706–846 MB/s KVM** with `evict_delta=0`, **419.7 MB/s TCG**). Default disk image is 4 GB sparse FAT32 (~55 MB gzipped for release).
- **AVX/AVX2 & Syscalls**: Kernel enables `CR4.OSXSAVE`, `XCR0` (`x87|SSE|AVX=0x7`), and 64-byte-aligned `XSAVE`/`XRSTOR` context switching (`src/fpu.c`); added `mlock`/`munlock`/`mlockall`/`munlockall`, `fadvise64`, and read-only `MAP_SHARED` demand paging on FAT files (197/197 syscalls audited, 0 gaps).
- **Static C++17 & OpenSSL 3.4.0**: Pinned Bootlin `x86-64--musl--stable-2024.05-1` (GCC 13.3.0) builds static C++17 (`std::thread`, `std::mutex`, `iostream`, exceptions, RTTI, `std::filesystem` — verified by `cpptest`), CPU-only `llama.cpp b5092` (SSE2 + AVX2), and static OpenSSL 3.4.0 (`openssl`, `ssltest`, `mpkg`).

