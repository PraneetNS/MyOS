# MyOS Automated Test Matrix

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

> **Source of Truth**: This document is generated automatically by `tools/gen_test_matrix.sh` directly from execution of `tools/test_boot.sh`. Do not edit by hand.

## Test Sessions Execution Matrix

| Session | Title | Status |
|:---|:---|:---:|
| **Session 1** | Booting and testing commands, VFS, utilities, and regressions | **PASS (10s)** |
| **Session 2** | Persistence test across QEMU reboot with the SAME disk.img | **PASS (2s)** |
| **Session 3** | Stage 14 IPC, pipes, redirections, pipelines, filters, and stress test | **PASS (4s)** |
| **Session 4** | Host-side FAT filesystem integrity check | **PASS (0s)** |
| **Session 5** | Low-memory boot test (-m 64) | **PASS (3s)** |
| **Session 6** | Live job control and interactive TTY signals over COM1 | **PASS (4s)** |
| **Session 7** | Stage 16 Time, RTC, sleeping wait queue, procfs, scheduler, and responsiveness | **PASS (8s)** |
| **Session 8** | Testing Newlib libc (libctest) and Lua 5.4 runtime | **PASS (4s)** |
| **Session 9** | Stage 18A /dev/fb0 mmap, mouse driver, and keyboard input layer | **PASS (2s)** |
| **Session 10** | Stage 18A poll(), select(), non-blocking I/O, and libc flag translation tests | **PASS (4s)** |
| **Session 10B** | 4 Concurrent Processes + Preemption Spinner Stress Test & fsck.fat | **PASS (29s)** |
| **Session 11** | Stage 18A Demo Apps (paint, screenshot, view, gfxdemo) and Crash Safety | **PASS (4s)** |
| **Session 12** | Stage 18A Step 8 Monitor Screendump, Color Channels, Input Injection, and VGA Fallback | **PASS (7s)** |
| **Session 13** | Stage 18B Step 6 Poweroff & Reboot with dirty filesystem buffer | **PASS (4s)** |
| **Session 15** | Model-Based LFN Stress Test (500 ops) & Host fsck.fat/mdir Verification | **PASS (4s)** |
| **Session 16** | Kernel Agents (Capabilities, Delegation, Budgets, Audit Hash Chain, agentctl, -m 64 boot) | **PASS (7s)** |
| **Session 17** | Intent Bus (intentd, libjson, libintent, peer identity, demo skills, approvals, intentctl, -m 64 boot) | **PASS (5s)** |
| **Session 18** | Model Daemon, host bridge, token budgets, and agent loop | **PASS (12s)** |
| **Session 19** | The Agent Desktop, accessibility tree, window capabilities, trusted approval UI, and killswitch | **PASS (6s)** |
| **Session 20** | Persistent agent memory (principals, memd, memctl) and semantic file index (indexd) | **PASS (5s)** |
| **Session 21** | Real networking, VirtIO net, TLS, and Agent-Safe Network Gateway | **PASS (13s)** |
| **Session 22** | x86-64 Long Mode, UEFI Boot, >4GB RAM, and CPU Hardening Suite | **PASS (16s)** |
| **Session 23** | Linux ABI Compatibility, Musl Libc, BusyBox, Lua, Python, TCC Self-Hosting | **PASS (12s)** |
| **Session 24** | POSIX Threads, Futex, Signal Routing, and Task Groups | **PASS (4s)** |
| **Session 25** | VirtIO-Blk DMA, VirtIO-Net, Dynamic Linking, Epoll, Limits & Leak Suite | **PASS (18s)** |
| **Session 26** | Stage C Real Software Ecosystem & Agent Sandboxes | **PASS (9s)** |
| **Session 27** | FAT32 Big Files (1.5GB), 5000-Entry Dir, 64KB Clusters & Bcache Throughput | **PASS (28s)** |
| **Session 28** | C++ Toolchain, llama.cpp (AVX2/SSE2), modeld, modelctl & GBNF Grammar | **PASS (128s)** |
| **Session 29** | OpenSSL 3.4.0, CA Bundle, Ed25519 mpkg Package Manager & 20-Seed Fault Injection | **PASS (9s)** |
| **Session 30** | Kernel IFC propagation and direct network sink | **PASS (3s)** |
| **Session 31** | AI loop end to end (ask, skilld, model adapters, approvals) | **PASS (14s)** |
| **Session 32** | Desktop shell, apps, app sandbox and assistant window | **PASS (53s)** |
| **Session 33** | Drivers and file systems | **PASS (244s)** |

---

## Verification Methodology
- Every session boots inside a hermetic QEMU x86-64 long-mode machine with serial I/O logging.
- Memory leak checks assert baseline versus final free physical frames within strict tolerances.
- Filesystem consistency is checked with host-side `fsck.fat -v -n disk.img` after dirty reboots and poweroffs.
- Capability violations, CPU time budget overruns, and token budget limits are strictly audited against cryptographic SHA-256 hash chains.
