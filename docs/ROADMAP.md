# Roadmap

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

What comes next, in this order. Each stage is finished and tested before the next one starts.

## Now

- **A. MyFS**: a file system of our own for the system disk. Copy-on-write, checksums on everything, snapshots, owners and permissions, and no damage after a power cut. FAT stays for the boot partition and for sticks. With an installer.
- **B. Users**: accounts, permissions, login and lock screen, `doas`, a key store for passwords and API keys, and a user of its own for each agent.
- **C. Updates and transactions**: system updates that go back by themselves when they fail, snapshots of your files, and agent runs that work on a copy which you review before it becomes real.

## Later

- **H1. Real hardware and more than one processor**: boot on real computers, APIC, one run queue per processor, spinlocks.
- **E1. More programs**: glibc programs, a web browser, an online package repository.
- **A2. Agents**: MCP and A2A with permission manifests, a scheduler that knows agents and their caches, and a small model tuned for the tools of MyOS.
- **V1. Assurance**: information-flow control from end to end (see [the present state](flow_control.md)), and a measured benchmark with attacks (see [the assessment](benchmark.md)).
- **U1. Everyday use**: languages and keyboard layouts, accessibility for people, a better first start.
- **M1. MicroVM guest**: MyOS as a small, fast-starting sandbox for agents on other systems.

## Done

| Version | |
|:---|:---|
| v0.12.0 | Speed: benchmarks against Linux, a tracer and a profiler, program starts 350 times faster, a disk cache that uses free memory, a clock without system calls and precise sleeps; fixes for errors that could stop the system; MyFS, an own copy-on-write file system, for other disks than the system disk (early) |
| v0.11.0 | Desktop, assistant, sandboxed apps, USB, SATA, NVMe, SD, more network cards, sound, ext2 to ext4 and seven more file systems, undo, teams and standing agents, a build for 1.25 MB of RAM |
| v0.10.0 | FAT32, AVX2, C++17, llama.cpp, OpenSSL, signed packages |
| v0.9.x | 64-bit mode, UEFI, Linux system calls, dynamic linking, CPython, Go, Rust, Git |

---

## 🌟 Good First Issues for New Contributors

Looking to get involved? Here are several beginner-friendly tasks:

1. **Add new shell built-ins (`userland/sh.c`)**:
   - Implement `alias`, `unalias`, or `history` command support, or `for` loops.
2. **Additional POSIX utilities (`userland/`)**:
   - Implement lightweight versions of `strings`, `fold`, `rev` or `comm`.
3. **TrueType Font Rendering Enhancements (`userland/libgfx/`)**:
   - Add text drop-shadow support or kerning adjustment.
4. **GUI App Improvements (`userland/paint.c`, `userland/view.c`)**:
   - Add a color palette picker to `paint.elf` or image zoom/pan controls to `view.elf`.
5. **Additional Network Tests (`userland/nettest.c`)**:
   - Write tests for ICMP echo payload matching or UDP broadcast packet filtering.

