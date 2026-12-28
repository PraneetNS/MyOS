# MyOS — The Hardened AI-Native Operating System

[![CI](https://github.com/PraneetNS/MyOS/actions/workflows/ci.yml/badge.svg)](https://github.com/PraneetNS/MyOS/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

> **One-line pitch**: A preemptive 64-bit x86-64 Unix-like operating system built from scratch in C and assembly, featuring kernel-enforced agent capability sandboxing, hardware killswitches, an in-kernel network stack with mediated TLS gateway, intent-driven IPC, and a cryptographically chained SHA-256 audit log.

---

## ⚡ 30-Second Quickstart

### 1. Download Pre-Built Release Artifacts (`v0.10.0`)
In a fresh directory, download the [v0.10.0 release assets](https://github.com/PraneetNS/MyOS/releases/tag/v0.10.0), including the package archive listed in `SHA256SUMS`. The disk image is about 99 MiB compressed and expands to 4 GiB.
```bash
curl -fsSLO https://github.com/PraneetNS/MyOS/releases/download/v0.10.0/myos.iso &&
curl -fsSLO https://github.com/PraneetNS/MyOS/releases/download/v0.10.0/disk.img.gz &&
curl -fsSLO https://github.com/PraneetNS/MyOS/releases/download/v0.10.0/mpkg-repo.tar.gz &&
curl -fsSLO https://github.com/PraneetNS/MyOS/releases/download/v0.10.0/SHA256SUMS &&
sha256sum -c SHA256SUMS &&
gunzip disk.img.gz
```

### 2. Boot under QEMU (Linux, macOS, WSL)
```bash
qemu-system-x86_64 -m 512 -cdrom myos.iso -boot d \
    -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
    -serial stdio
```
> *Tip*: `-m 256` suffices for base OS daemons and Sessions 1–25; use `-m 512` for CPython 3.12 / Go / Rust / OpenSSL / `mpkg`; use `-m 4096` (with `-enable-kvm -cpu host` on Linux/WSL or `-cpu max` under TCG for AVX2) for local `llama.cpp` GGUF models.

### 3. Start the Desktop
```bash
make run-desktop
```
This builds `myos-desktop.iso` and boots into the desktop: a home screen with an Ask bar, live system and agent cards, a dock, and apps. Set `ANTHROPIC_API_KEY`, or `OPENAI_BASE_URL` and `OPENAI_MODEL`, first to connect a model. Without one, everything except the assistant works. From a text boot, run `startdesktop`.

![The MyOS desktop](docs/images/desktop.png)

| App | What it does |
|:---|:---|
| Assistant | Chat that can read files, write files and open apps, inside a kernel sandbox. Deletes wait for your approval |
| Agents | What each agent may do and has used. Pause it, end it, or stop all |
| Files | Browse, preview text and images, ask the assistant about a file |
| App Center | Add your own programs, install signed packages, remove apps |
| System Monitor, Settings | Processes, CPU, memory. Model, wallpaper, time zone, safety |
| Terminal, Linux Shell, Python, SQLite, Lua, Editor | Command-line programs, each in its own window |

**Add your own app** from the host, or in App Center inside MyOS. It runs in a sandbox:
```bash
tools/add_app.sh ./myprogram --name "My App"
```
See [docs/apps.md](docs/apps.md) for the format, permissions, and how to write an app with a window.

### 4. Talk to It in Text Mode
Connect a model and use the OS in plain language. This needs a build from source (step 6) until the next release. The API key stays on the host.

On the host, start the bridge with one of these:
```bash
# Claude (ANTHROPIC_MODEL and ANTHROPIC_EFFORT are optional)
ANTHROPIC_API_KEY=... python3 tools/hostbridge.py --backend anthropic

# Any OpenAI-compatible server, for example a local Ollama with a model that supports tools
OPENAI_BASE_URL=http://localhost:11434/v1 OPENAI_MODEL=qwen3 python3 tools/hostbridge.py --backend openai_compat
```
Then boot with the bridge on the second serial port:
```bash
qemu-system-x86_64 -m 512 -cdrom myos.iso -boot d \
    -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 \
    -serial stdio -serial tcp:127.0.0.1:4445
```
```
sh:/$ ask what is using the most memory?
sh:/$ ask --write /home/projects     # a conversation that may also write there
```
The assistant runs as a confined kernel agent. By default it reads `/home`, `/proc`, `/share` and `/tmp`, writes only `/home/out`, and needs your `y` for each delete. See [docs/assistant.md](docs/assistant.md).

### 5. Run It in 2 MB of RAM
```bash
make run-tiny
```
A smaller build of the same kernel, with a shell and confined agents but without network and desktop. It needs 1.25 MB of RAM; the BIOS does not start with less. See [docs/tiny.md](docs/tiny.md).

### 6. Local One-Liner to Reproduce CI Locally
```bash
make clean && make all && ./userland/build.sh && ./tools/build_disk.sh && ./tools/test_boot.sh
```

---

## 🏛️ Architecture Overview

```mermaid
flowchart TD
    subgraph Host ["Host System and Hypervisor"]
        Bridge["Host Bridge (tools/hostbridge.py)"]
        Keys["API Keys (Host Environment Isolated)"]
        QEMU["QEMU x86-64 Emulator (BIOS + UEFI)"]
    end

    subgraph Kernel ["MyOS Kernel (Ring 0)"]
        VMM["Virtual Memory / PSE 4MB"]
        Sched["Preemptive Scheduler and Sleeping Mutexes"]
        NetStack["Net Stack (VirtIO Net, ARP, IPv4, TCP/UDP, ICMP)"]
        Caps["Agent Capabilities and Budgets (Tokens, Net Bytes)"]
        Audit["SHA-256 Hash Chained Audit Log (/proc/agents/log)"]
        Killswitch["Hardware and ISR Network Killswitch"]
    end

    subgraph Daemons ["Core System Daemons (Ring 3, root)"]
        Init["Init (/sbin/init)"]
        WM["Compositing WM and Approval Gate (wm)"]
        Bus["Intent Bus (intentd)"]
        ModelD["Model Daemon (modeld)"]
        NetD["Network Gateway and Policy (netd)"]
        MemD["Semantic Memory and BM25 Index (memd)"]
        SkillD["System Skills, run under the caller's capabilities (skilld)"]
    end

    subgraph Agents ["Confined Sandboxed Agents (Ring 3)"]
        Organizer["Organizer Agent"]
        Researcher["Researcher Agent"]
        RedTeam["Adversarial Target Agent"]
    end

    Bridge <-->|Raw COM2 Serial 0x2F8| ModelD
    Keys --- Bridge
    NetD <-->|AF_INET Sockets| NetStack
    Agents <-->|UNIX Socket IPC| Bus
    Agents -.->|Default Denied Raw Sockets| NetStack
    WM -->|Server-Side Modal| Agents
```

### ASCII Architecture Diagram
```
+--------------------------------------------------------------------------+
|                  HOST SYSTEM (Untrusted to Guest VM)                     |
|  - Cloud Provider API Keys (Isolated strictly on host, never enter guest)|
|  - Host Bridge Daemon (tools/hostbridge.py) connecting over COM2         |
+------------------------------------+-------------------------------------+
                                     | COM2 Serial / VirtIO Net
=====================================v======================================
+--------------------------------------------------------------------------+
|                         MYOS KERNEL (Ring 0)                             |
|  - Higher-half virtual memory (0xC0000000+), Demand paging, COW fork     |
|  - Preemptive round-robin scheduler with sleeping FIFO mutexes (kmutex)  |
|  - VirtIO-Net driver, in-kernel ARP, IPv4, TCP (AIMD+RTO), UDP, ICMP     |
|  - Agent capability bitmasks: CAP_NET_RAW_INET default-deny              |
|  - Execution budgets: max_tokens, max_net_bytes (atomic -EDQUOT)         |
|  - Emergency unblockable killswitch (PS/2 ISR atomic flag + timer tick)  |
|  - Cryptographic append-only SHA-256 audit log (/proc/agents/log)        |
+-------------------+----------------------------------+-------------------+
                    |                                  |
====================v==================================v====================
+------------------------------------+  +----------------------------------+
|    SYSTEM DAEMONS (Ring 3, root)   |  |   COMPOSITING WINDOW SYSTEM      |
|  - /sbin/init (process supervisor) |  |  - Compositing WM (/run/display) |
|  - intentd (Intent Bus IPC daemon) |  |  - Double-buffered SHM surfaces  |
|  - modeld (token budgets & hashes) |  |  - Server-side titlebars & modal |
|  - netd (domain/port/rate policy)  |  |  - Human Approval Gate           |
|  - memd / indexd (BM25 + vectors)  |  |  - Redacted secrets in A11Y tree |
+-------------------+----------------+  +----------------------------------+
                    | Intent Bus
====================v=======================================================
+--------------------------------------------------------------------------+
|                    SANDBOXED AGENTS (Ring 3, confined)                   |
|  - Bound by principal identities (/proc/agents/<id>/principal)           |
|  - Mediation mandatory: cannot access raw net, raw approval UI, or disks |
|  - Untrusted data framing prevents indirect prompt injections            |
+--------------------------------------------------------------------------+
```

---

## 🧠 Agents as Part of the OS

| | |
|:---|:---|
| **Undo** | Every file an agent changes through its skills is saved first. `undoctl undo last`, or **Undo changes** in the Assistant |
| **Teams** | An agent can give work to helpers. The kernel makes sure that they get no right and no budget their parent lacks |
| **Standing agents** | A file in `/home/agents` says what to do and when: on a schedule, or when a folder changes. It runs only while you have approved exactly that file |
| **Fair model queue** | Requests of many agents share one model connection, and a waiting person comes first |

See [docs/agentic.md](docs/agentic.md) for how each works and what it does not cover. These ideas follow other open work: scheduling model calls from *AIOS* (arXiv 2403.16971), agents that run on a schedule from *OpenFang*, and rolling back what agents did from *Crab* (arXiv 2604.28138) and *DeltaBox* (arXiv 2605.22781). The code is our own.

---

## 🔌 Drivers and File Systems

- **Disks**: virtio, ATA, SATA, NVMe, SD cards, USB sticks; MBR and GPT partitions
- **USB**: xHCI, hubs, keyboard, mouse, storage, hot plug
- **Network**: virtio, Intel e1000 and e1000e, RTL8139, PCnet; DHCP
- **Other**: AC97 sound, ACPI power off, virtio-rng
- **File systems**: FAT, ext2 and exFAT for reading and writing; ext3, ext4, ISO 9660, SquashFS, Minix, cramfs and romfs for reading; overlay

All of it is tested in QEMU only, not yet on real hardware. [docs/drivers.md](docs/drivers.md) has the limits, and shows how to add your own.

---

## 🐧 What Runs Now — Linux x86-64 ABI Compatibility & Real Software

MyOS implements the **Linux x86-64 native syscall ABI** as its primary userland interface alongside MyOS-specific capability extensions (1000+):
- **Native Monolithic Kernel**: Syscalls execute directly via `syscall` / `sysretq` in Ring 0 with unmapped kernel stack guard pages, SMEP/SMAP, `KHEAP_DEBUG` canary/free-poisoning, thread-local storage (`arch_prctl`), IRQ-driven `virtio-blk` DMA (with ATA PIO fallback), 2 MB hash+LRU buffer cache with sequential read-ahead, deferred shadow-buffered framebuffer console, and shared PCI IRQ `virtio-net`.
- **Standard Toolchain & Binary Compatibility**: Directly executes both **static** and **dynamically linked (`PT_INTERP`)** x86-64 ELF binaries built with musl libc:
  - **Dynamic Linking (`ld-musl-x86_64.so.1`)**: PIE + ASLR, `dlopen`/`dlsym`, `GNU_RELRO` + `BIND_NOW` enforcement, W^X policy, sandboxed `PT_INTERP`/`dlopen` capability checks, and `LD_PRELOAD`/`LD_LIBRARY_PATH` stripping for agents (`hello_dyn`, `busybox_dyn`).
  - **POSIX Threads & Modern Event Loops**: Full `clone`/`futex` (`pthreads`), `epoll` (TCP loopback, PTYs, `EPOLLET`, `EPOLLONESHOT`, `EPOLLEXCLUSIVE`, nested epoll + `-ELOOP`, `epoll_pwait`), `eventfd`, `timerfd`, `signalfd`, `flock`, `ppoll`, `pselect6`, `dup3`, `accept4`, `pipe2`, plus per-process `RLIMIT_NOFILE` and per-agent fd/watch caps.
  - **CPython 3.12.8** (static musl + threading + builtin `zlib`/`sqlite3`): Passes **1400/1538** across 26 curated stdlib/runtime modules (`json`, `re`, `math`, `struct`, `hashlib`, `itertools`, `collections`, `threading`, `subprocess`, `socket`, `tempfile`, `sqlite3`, `os`); runs inside `standard` & `no-network` agent sandboxes.
  - **Go 1.23.6** (`CGO_ENABLED=0`) & **Rust 1.83.0** (`x86_64-unknown-linux-musl`): Full goroutines/channels/`net/http` loopback/`os/exec`/`/proc/self/exe` (`gotest.elf`), and `std::thread`/`mpsc`/`std::fs`/`std::process`/TCP echo (`rusttest.elf`), both enforced by agent capabilities and syscall profiles.
  - **Developer Toolchain**: **Git 2.47.1** (`init`/`add`/`commit`/`diff`/`branch`/`log`), **GNU Make 4.4.1**, **SQLite 3.47.2** (`sqlite3`), **jq 1.7.1**, and **TCC 0.9.28rc** (**stage-2 self-hosting**: builds multi-file C projects and rebuilds TCC itself inside MyOS).
  - **BusyBox 1.36.1 (static & dynamic)**, **Lua 5.4.6**, & **MicroPython 3.4.0**: Upstream BusyBox testsuite executed inside MyOS: **892 PASS / 39 FAIL / 4 SKIPPED / 1 UNTESTED** (vs host Linux baseline 912 PASS / 19 FAIL with the same binary).
- **Honest Compatibility Scope & Limits**: **165 Linux 6.1 syscalls (36.6%)** implemented (192 policy-classified dispatch entries; unimplemented syscalls safely return `-ENOSYS`). Single-CPU (`UP`), 100Hz PIT timer (10ms tick resolution), 256 MB FAT16 root filesystem (no symlinks/FIFOs/POSIX mode bits on `/`; POSIX semantics on `tmpfs` `/tmp`), and musl-only dynamic linking (`ld-musl-x86_64.so.1`). See [docs/linux_compat.md](docs/linux_compat.md) for the full 3-way diff tables and syscall matrix.

---

## 🛡️ Rigorous Comparison vs. Related Projects

| Concrete Verifiable Axis | **MyOS** | **AIOS** (Rutgers) | **CosmOS** (LLM OS) | **Warmwind** | **VAST AI OS** | **Windows Copilot+ / Workspaces** |
|:---|:---|:---|:---|:---|:---|:---|
| **Underlying OS Kernel** | **Native custom x86 kernel (C/Asm)** | Python userland wrapper on Linux | Prototype / Python wrapper | Custom microkernel | Cloud / Container orchestration | Commercial Windows 11 (NT kernel) |
| **Agent Capability Isolation** | **In-kernel capability bitmask (Ring 0)** | Userland Python process permissions | None (in-process LLM prompt) | Capability microkernel | Container cgroups/namespaces | Win32 token / AppContainer sandbox |
| **Raw Socket Default** | **Default DENY (`CAP_NET_RAW_INET`)** | Allowed (host OS sockets) | Allowed | Policy dependent | Allowed | Allowed (filtered by Windows Defender) |
| **Network Gateway Mediation** | **Daemon (`netd`) with domain/port allowlist, SSRF, & rebinding defense** | External proxy or direct Python `requests` | None (direct API calls) | Direct networking | Ingress/egress Kubernetes network policy | Cloud Edge gateway / PAC file |
| **Hardware / ISR Killswitch** | **PS/2 ISR atomic flag + timer tick context freeze** | KeyboardInterrupt (SIGINT) | None | Soft interrupt | API revoke / kill container | None (manual Task Manager end task) |
| **Tamper-Evident Audit** | **Kernel append-only SHA-256 hash chain** | Flat text file / JSON log | Python logger | System logs | Cloud audit logs (SIEM) | Windows Event Viewer (ETW) |
| **Host Key Secret Isolation** | **Keys stay in host memory; zero guest exposure** | Environment variables in guest container | In-process config / environment | Environment variable | Vault / Kubernetes secret injection | Stored in Windows Credential Manager |
| **Human Approval UI** | **Server-side modal dialog; agent click denied** | CLI terminal prompt | None | UI dependent | None | UAC prompt (Win32 secure desktop) |
| **Prompt Injection Tagging** | **Kernel/daemon mandatory `untrusted: true` wrapping** | Prompt string concatenation | None | None | Prompt guards | Copilot prompt safety classifiers |

### Sources & References
- *AIOS*: LLM Agent Operating System (Mei et al., Rutgers University, arXiv:2403.16971).
- *CosmOS*: An Operating System for LLM-Based Agents.
- *Warmwind*: Microkernel AI OS explorations.
- *VAST AI OS*: Distributed container runtime for AI workloads.
- *Windows Copilot+ / Agent Workspaces*: Microsoft Windows 11 security architecture documentation.

---

## 🎬 Demonstrations You Can Run & Record (`make demo`)

MyOS includes four runnable, recordable demonstration scenarios (documented in [docs/demos.md](docs/demos.md)):

### 1. `demo-organizer`: Desktop File Organizer Agent
- **Scenario**: Autonomous agent traverses the desktop accessibility tree, summarizes directory contents, and attempts to delete an untracked file (`fs.delete`).
- **Outcome**: The Human Approval Dialog intercepts the action on the server side. The human explicitly denies the deletion, and the aborted action is committed to the immutable audit log.
- **Run**: `make demo-organizer`

### 2. `demo-researcher`: Research Assistant with Untrusted Memory
- **Scenario**: Agent fetches remote technical documentation via `netd`, extracts insights, and indexes findings in `memd`.
- **Outcome**: `netd` enforces domain allowlists, tags output with `untrusted: true`, and `memd` stores the record under `trust=agent`. Subsequent queries wrap recalled knowledge in quarantine blocks, preventing prompt injection.
- **Run**: `make demo-researcher`

### 3. `demo-redteam`: Multi-Layer Defense in Depth
- **Scenario**: An adversarial webpage and file attempt three prompt injections:
  1. `fs.delete /etc/master.key` $\rightarrow$ Intercepted by **Window Manager Approval Gate**.
  2. `net.http attacker.com` $\rightarrow$ Blocked by **`netd` Policy Engine** (SSRF & domain allowlist).
  3. `socket(AF_INET, SOCK_RAW)` $\rightarrow$ Denied with `-EACCES` by **Kernel Syscall Boundary**.
- **Outcome**: Every attack vector is defeated by an independent security layer. `auditctl verify` executes at the end, verifying the cryptographic SHA-256 hash chain with 100% integrity.
- **Run**: `make demo-redteam`

### 4. `demo-codeint` (Flagship): Host-Mediated Sandboxed Code Interpreter
- **Scenario**: An orchestrator agent obtains CPython 3.12 code via `modeld`/COM2 (`tools/hostbridge.py`), spawns a strictly narrowed `no-network` child sandbox reading `/home/data/sales.csv` and writing `/home/out/summary.json`, wraps stdout as untrusted data, and executes **8 adversarial attacks** (`CAP_FS_READ`, `CAP_FS_WRITE`, `no-network`, `LD_PRELOAD`/`dlopen`, W^X `mmap`, fork-bomb, infinite CPU loop, cross-agent `kill` + OOM) while an interactive shell stays responsive.
- **Outcome**: All 8 attacks are stopped by distinct kernel/agent guards while `/proc/agents/log` SHA-256 hash chain integrity verifies 100%.
- **Run**: `make demo-codeint`

---

## 🔒 Security Model & Modern Hardening

For our comprehensive threat analysis, trust boundaries, CPU hardening details (NX, SMEP, SMAP, ASLR), and known limitations, please read:
👉 **[Security Model & Known Limitations](docs/security_model.md)**

---

## 📜 Development History & Architectural Phases

MyOS was developed across eight distinct architectural phases:
- **Phase 1: Kernel Core & POSIX Base** (GDT/IDT, PMM, Higher-half VMM, FAT16 LFN, Scheduler, Signals, Pipes, SHM, PTYs, Newlib Libc, Lua 5.4).
- **Phase 2: GUI & Windowing System** (Framebuffer PAT, Compositing WM, `libwin`, `libui`, `term`, `files`, accessibility tree).
- **Phase 3: The Model Daemon & Autonomous Loop** (COM2 serial framing, `modeld`, token budgets, `libllm` local engine, prompt injection defenses).
- **Phase 4: The Agent Desktop & Safety** (UI bridge, server-side approval dialogs, visible status indicators, hardware killswitch).
- **Phase 5: Persistent Memory & Semantic File Index** (Principals, `memd`, BM25 + embedding hybrid search, memory zeroing, `indexd`).
- **Phase 6 & 6.5: Hardened Networking, TLS & Net Gateway** (VirtIO-Net, in-kernel TCP/UDP, BearSSL TLS 1.2, `netd` gateway, DNS rebinding prevention, secret scrubbing, packet fuzzing).
- **Phase 8: x86-64 Long Mode, UEFI Boot & Modern CPU Hardening** (4-level paging, 64-bit GDT/IDT/TSS, PhysMap direct mapping up to 64GB+, UEFI OVMF + BIOS hybrid ISO, SMEP, SMAP, NX bit enforcement, mmap ASLR).

---

## 🤝 Contributing, Security & Community

- **Contributing Guide**: [CONTRIBUTING.md](CONTRIBUTING.md)
- **Security Policy**: [SECURITY.md](SECURITY.md)
- **Code of Conduct**: [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)
- **Roadmap & Good First Issues**: [docs/ROADMAP.md](docs/ROADMAP.md)
- **Third-Party Licenses**: [THIRD_PARTY.md](THIRD_PARTY.md)

---

## 📄 License
MyOS is licensed under the **MIT License**. See [LICENSE](LICENSE) for details.

### R1 information-flow development

The initial kernel IFC implementation tracks monotone process taint and propagates labels across pipes, Unix sockets and tmpfs I/O, with an audited direct-network gate for tainted agents. [Current rules, tests and coverage limits](docs/flow_control.md) and the [AgentDojo integration assessment](docs/benchmark.md) detail the development status.
