# MyOS in very little memory

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

`make TINY=1` builds a second, small MyOS from the same sources. It runs with **1.25 MB of RAM**
(`-m 1280K` in QEMU). At that size it has the root disk mounted, a shell on the serial port, file
commands, and an agent that the kernel confines and audits, with its model on the host. The limit
is the BIOS: SeaBIOS does not start with less. MyOS itself still has about 224 KB free there.

```
make TINY=1          # myos-tiny.img (disk with its own boot sector) and myos-tiny.iso (GRUB)
make run-tiny        # QEMU with 2 MB
python3 tools/hwtest_tiny.py
```

All numbers here were measured in QEMU 10.2.1 (`pc` machine, SeaBIOS, KVM, virtio disk). It has not
run on real hardware. The CPU must support 1 GB pages, as for the normal build.

## Results

| `-m` | Usable RAM | In use at the prompt, with `free` running | Free |
|---|---:|---:|---:|
| 1272K | the BIOS does not start | | |
| **1280K** | 880 KB | 656 KB | 224 KB |
| 1536K | 1008 KB | 656 KB | 352 KB |
| 2M | 1520 KB | 664 KB | 856 KB |
| 4M | 3568 KB | 716 KB | 2852 KB |
| 16M | 15856 KB | 992 KB | 14864 KB |

Usable RAM is what the BIOS reports as free. Of 2 MB, 384 KB is the hole for video memory and ROMs
below 1 MB. SeaBIOS keeps another 140 KB, mostly for ACPI tables (`-machine acpi=off` gives 128 KB
of that back at 2 MB). The use grows slowly with the RAM because the disk cache does.

The normal build on the same machine:

| | Normal | Small |
|---|---:|---:|
| Smallest size that works | 16 MB (of 8, 10, 12 and 16 tried; the others ended in a kernel panic before this work) | 1.25 MB |
| In use at the prompt | 12.9 MB with 16 MB, 14.6 MB with 256 MB | 0.66 MB |

This is not a like-for-like comparison: the normal system also starts its daemons (bus, model, memory,
index, network), which the small one does not have.

### GRUB

GRUB needs more memory than the system. `myos-tiny.iso` with the same kernel starts with 4 MB and
fails with 3 MB. Below 4 MB the disk image therefore boots itself: `boot/tiny_boot.s`, one sector,
reads the kernel from the reserved sectors in front of the FAT and hands it a Multiboot2 memory map.

## Where the memory goes

Kernel tables (KB):

| | Normal | Small | How |
|---|---:|---:|---|
| Code and constants | 432 | 241 | `-Os`, unused sections dropped, no network, framebuffer, keyboard, mouse, test hooks or diagnostics |
| Thread groups | 591 | 3 | from the heap, only for running processes |
| Frame bitmap | 512 | 2 | up to 64 MB instead of 16 GB |
| Process table | 374 | 28 | 16 processes, no AVX state |
| Network buffers | 195 | 0 | |
| Agents | 184 | 23 | 4 agents |
| Open files | 156 | 20 | 64 |
| Pseudo terminals | 153 | 1 | 1 |
| Audit log | 64 | 8 | the last 55 entries |
| Text buffer for reading the audit log | 64 | 0.5 | now one entry at a time, in both builds |
| All static data | 2545 | 165 | |
| **Kernel image in memory** | **2977** | **412** | |

Allocated while running (KB):

| | Normal | Small |
|---|---:|---:|
| Disk cache | 1024 to 2048 | 16 to 1024 (1/48 of the RAM) |
| Disk transfer buffers | 128 (driver) + 144 (cache) | 4 + 8 |
| Heap at boot | 1024 to 2048 | 8, and free pages are given back |
| Kernel stack per process | 64 | 12 |
| Each running tinybox process, everything included | not measured | about 50 |

Three more things keep processes small:

- One program, `userland/tiny/tinybox.c` (14 KB of code, no C library), is init, the shell and all commands.
- Processes that run the same file share its read-only pages. A write to the file ends the sharing for
  processes started later. Pages charged to an agent are never lent to anyone else.
- The user stack lies next to the program, which saves two page tables per process.

## What it can do

- FAT16/FAT32 root disk, romfs, tmpfs, loop devices, `mount`, pipes, signals, threads, Unix sockets, epoll,
  and the same system call interface. Lua, BusyBox and a static musl test program ran unmodified with 2 MB.
  With 1280K, Lua and the musl test run out of memory and are ended.
- Agents with the same capability checks, budgets and hash-chained audit log as the normal kernel:
  `confine -r /home cat /tmp/x` runs a command that may only read `/home`.
- `ask GOAL` lets a model on the host work through a confined agent, with `tools/hostbridge.py` on the
  second serial port. The model's tools run inside the agent. A separate process outside it talks to the
  bridge and charges the tokens. It may read `/home` and write only `/home/out/agent`. This was tested with
  the scripted mock model of the bridge, not with a real one.

Not included: network, graphics, keyboard and screen input, the desktop, and all daemons. `AF_INET`
sockets fail with `EAFNOSUPPORT`. Limits are in `src/config.h`: 16 processes, 32 files per process, paths up to
255 characters, 32 arguments, 4 KB of arguments and environment. Programs that expect more fail; for example
`threadtest` stops in its test that starts 100 threads without checking for errors.

## When memory runs out

- A system call that cannot get memory returns an error.
- A process that touches memory that cannot be provided is ended. In the small build it is the largest
  process instead, but never process 1.
  The normal build still ends the process that asked. With 10 and 12 MB it now keeps running with some of its
  daemons ended, but with 8 MB that process can be init, and then the system halts.
- If that happens inside a system call, the kernel may hold locks. It then maps a scratch page, finishes the
  call, and ends the process on the way out. The last 8 frames are kept back for this. A read of many
  megabytes on a file system other than FAT could still use them up. That case was not tested.

`tools/hwtest_tiny.py` runs a confined command with the memory used up to about 20 different degrees and
checks that not one KB is lost.

Three bugs were found on the way and fixed in the normal kernel too:

- Running out of memory, or an agent running out of its page budget, inside `read()` stopped the whole system
  with "mutex held at syscall return or process exit".
- After `fork`, `mprotect(PROT_WRITE)` on a read-only private page made it writable in place, so parent and
  child could change each other's memory.
- `sysinfo()` wrote 120 bytes into the 112-byte Linux structure.

## Going lower

The next limit is the firmware, not MyOS. With 1 MB only the 640 KB below the hole would be RAM. The system
needs about 656 KB today, so that would take a different BIOS and a kernel smaller by some 50 to 100 KB.

We make no claim about how much memory Linux needs: we have not measured it.
