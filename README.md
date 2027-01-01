# MyOS

[![CI](https://github.com/PraneetNS/MyOS/actions/workflows/ci.yml/badge.svg)](https://github.com/PraneetNS/MyOS/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

**An operating system where AI agents are a kernel feature.** MyOS is a 64-bit x86 system written from scratch in C and assembly. You can ask it to do things in plain language. The kernel, not the model, decides which files, programs and network addresses an agent can reach.

It has its own kernel, drivers, file systems, network stack and desktop, and it runs many unmodified Linux programs. A small build runs in 1.25 MB of RAM.

![The MyOS desktop](docs/images/desktop.png)

> **Status:** a research and learning project, tested in QEMU. It has not run on a real computer yet. Do not trust it with important data.

## Contents

- [What it can do](#what-it-can-do)
- [Quick start](#quick-start): [release](#try-the-release), [build](#build-from-source), [desktop](#start-the-desktop), [model](#connect-an-ai-model), [2 MB](#run-in-2-mb-of-ram)
- [Using MyOS](#using-myos): [desktop](#desktop), [assistant](#assistant), [agents](#agents), [your own apps](#add-your-own-apps), [packages](#packages), [commands](#commands)
- [How it works](#how-it-works)
- [Security](#security)
- [Linux programs](#linux-programs)
- [Drivers](#drivers) and [file systems](#file-systems)
- [Networking](#networking)
- [Performance](#performance) and [memory use](#memory-use)
- [Local models](#local-models)
- [Demos](#demos), [tests](#tests), [limits](#limits)
- [Source layout](#source-layout), [documentation](#documentation), [contributing](#contributing)

## What it can do

| Area | |
|:---|:---|
| **AI** | Assistant on the desktop and in the shell, teams of agents, agents that work on a schedule, undo, memory, file search. Works with Claude, any OpenAI-compatible server, or a small local model |
| **Safety** | Per-agent permissions and budgets in the kernel, approval dialogs, a stop-all key, an audit log that shows tampering |
| **Desktop** | Window manager, launcher, dock, 12 apps, sandbox for the apps you add |
| **Linux programs** | 177 Linux system calls. Runs Python 3.12, Git, SQLite, BusyBox, Lua, GNU Make, a C compiler, Go and Rust programs |
| **Hardware** | SATA, NVMe, SD, USB, five families of network card, sound, ACPI power off |
| **File systems** | FAT, ext2, exFAT, ext3, ext4, ISO 9660, SquashFS, overlay and more |
| **Network** | Own TCP/IP stack, DHCP, DNS, TLS 1.2, and a gateway that controls what agents may contact |
| **Small** | Shell, files and confined agents in 1.25 MB of RAM |

## Quick start

You need QEMU. The commands are for Linux or WSL2 on Windows.

### Try the release

The [v0.12.0 release](https://github.com/PraneetNS/MyOS/releases/tag/v0.12.0) has the desktop, the assistant and the Linux programs. The disk image unpacks to 4 GB.

```bash
base=https://github.com/PraneetNS/MyOS/releases/download/v0.12.0
for f in myos.iso myos-desktop.iso disk.img.gz mpkg-repo.tar.gz SHA256SUMS; do curl -fLO "$base/$f"; done
sha256sum -c SHA256SUMS && gunzip disk.img.gz

qemu-system-x86_64 -m 1024 -vga std -cdrom myos-desktop.iso -boot d \
    -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 -serial stdio
```

The desktop opens in the QEMU window, and a shell in the terminal; type `help` there. `myos.iso` starts in text mode instead. Add `-enable-kvm -cpu host` on a Linux host for much more speed. The assistant needs a [model](#connect-an-ai-model); everything else works without one.

### Build from source

On Ubuntu 24.04 or similar:

```bash
sudo apt-get install -y make gcc-multilib g++-multilib musl-tools mtools dosfstools \
    grub-pc-bin grub-common xorriso qemu-system-x86 python3 fonts-dejavu-core

# Cross compiler (x86_64-elf GCC with Newlib), prebuilt
mkdir -p ~/opt
curl -fL https://github.com/PraneetNS/MyOS/releases/download/toolchain-v1/x86_64-elf-toolchain.tar.gz | tar -xz -C ~/opt

git clone https://github.com/PraneetNS/MyOS.git && cd MyOS
make all                  # kernel and myos.iso
./tools/build_disk.sh     # programs and disk.img
make run                  # text mode, in this terminal
```

`tools/toolchain/build.sh` builds the cross compiler from source instead; run it as root. Booting through UEFI also needs the package `grub-efi-amd64-bin` at build time.

**Linux programs are optional.** This basic build has the MyOS programs and Lua, but not BusyBox, Python, SQLite, Git and the others, so the desktop's Linux Shell, Python and SQLite apps do not start. To add them, build them once before `build_disk.sh`:

| Script | Adds |
|:---|:---|
| `tools/toolchain/build_stagec.sh` | CPython, SQLite, Git, GNU Make, jq, Go and Rust test programs |
| `tools/toolchain/build_cpp.sh` | llama.cpp for local models, C++ test program |
| `tools/toolchain/build_openssl.sh` | OpenSSL and the package manager `mpkg` |
| `tools/mkrepo /opt/myos-thirdparty/mpkg-repo` | The signed package repository |

They write to `/opt/myos-thirdparty`, where `build_disk.sh` finds them. BusyBox, MicroPython and TCC are separate: the [CI workflow](.github/workflows/ci.yml), step "Setup Thirdparty Musl Tools", has the exact commands for everything.

### Start the desktop

```bash
make run-desktop
```

This opens a QEMU window with 1 GB of RAM, and uses KVM if it can. To change that, set `MYOS_MEM` (in MB) or `MYOS_DISK`. In a system that booted to text on a graphical screen, run `startdesktop`.

### Connect an AI model

Everything except the assistant works without a model. Set one of these before `make run-desktop`:

```bash
# Claude
export ANTHROPIC_API_KEY=...

# or any OpenAI-compatible server, for example Ollama with a model that can use tools
export OPENAI_BASE_URL=http://localhost:11434/v1 OPENAI_MODEL=qwen3
```

The key stays on your computer. A small program there, `tools/hostbridge.py`, talks to the model, and MyOS talks to that program over a virtual serial port.

| Variable | Meaning | Default |
|:---|:---|:---|
| `ANTHROPIC_API_KEY` or `ANTHROPIC_AUTH_TOKEN` | Use Claude | |
| `ANTHROPIC_MODEL`, `ANTHROPIC_EFFORT` | Model and effort | `claude-opus-5-6`, `medium` |
| `OPENAI_BASE_URL`, `OPENAI_API_KEY` | Use an OpenAI-compatible server | `https://api.openai.com/v1` |
| `OPENAI_MODEL` | Its model | `gpt-4o-mini` |

In text mode, start the bridge yourself, then QEMU with a second serial port:

```bash
python3 tools/hostbridge.py --backend anthropic &      # or openai_compat, or mock for tests
qemu-system-x86_64 -m 512 -cdrom myos.iso -boot d \
    -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 \
    -serial stdio -serial tcp:127.0.0.1:4445
```

> What the assistant reads is sent to the model you connected. The assistant has been tested with scripted stand-ins that check the API rules, **not yet with a live model**.

### Run in 2 MB of RAM

```bash
make run-tiny
```

This builds and starts a small version of the same kernel, with a shell and confined agents but no network or desktop. See [Memory use](#memory-use).

## Using MyOS

### Desktop

| App | What it does |
|:---|:---|
| Assistant | Chat that can read and write files, start apps and use helper agents. **Undo changes** takes back what it did |
| Agents | What each agent may do and has used. Pause or end it; approve standing agents |
| Files | Browse, preview text and images, ask the assistant about a file |
| App Center | Add your own programs, install packages, remove apps |
| System Monitor | Processes, CPU and memory |
| Settings | Model, wallpaper, time zone, safety |
| Terminal, Linux Shell, Editor, Python, SQLite, Lua | Command-line programs, each in its own window |

| Keys | Action |
|:---|:---|
| Super | Launcher: type to find an app, or to ask the assistant |
| Super+Space | Assistant |
| Alt+Tab, Alt+F4 | Switch windows, close a window |
| **Ctrl+Alt+Esc** | **Pause or resume all agents** |

### Assistant

```
ask what is using the most memory?        one question
ask                                       a conversation
ask --write /home/projects                it may also change files there
```

By default it may read `/home`, `/proc`, `/share` and `/tmp`, and write only to `/home/out`. Each delete needs your yes. Its budget is 200,000 tokens per session. More in [docs/assistant.md](docs/assistant.md).

### Agents

**Undo.** Changes that agents make through the file skills are saved first:

```
undoctl list
undoctl undo last
```

**Teams.** An agent can hand parts of a job to helpers. A helper never gets a right or a budget that its parent lacks. At most 4 helpers run per agent, in 3 levels.

**Standing agents** work on a schedule or when a folder changes. Describe one in `/home/agents/tidy.agent`:

```
goal=Sort new files in /home/inbox into folders by type
on=/home/inbox
read=/home/inbox
write=/home/inbox
tokens=20000
```

Use `every=30m` or `at=08:00` in place of `on=` for a schedule. It runs only after `agentd approve tidy`, and any change to the file withdraws the approval.

**Build a sandbox by hand** and run any program in it:

```
sh:/$ agentctl create demo --fs-read /home --fs-write /home/out --exec /bin --procs 4
Agent 1 created: demo
sh:/$ agentctl run 1 cat /etc/init.conf
[agent 1] DENIED: open_read on '/etc/init.conf'
sh:/$ agentctl log
```

`agentrun <name> --goal "..."` starts a model-driven agent with permissions you choose.

**Memory and search.** Agents can keep notes (`mem.`) and search your files by meaning (`fs.search`). You can see and delete what they stored with `memctl`. Notes from agents are marked as untrusted.

More in [docs/agentic.md](docs/agentic.md) and [docs/agents.md](docs/agents.md).

### Add your own apps

From your computer, while MyOS is shut down:

```bash
tools/add_app.sh ./myprogram --name "My App"
```

Or inside MyOS, in App Center or with `appctl install /home/myprogram --name "My App"`.

It accepts Linux x86-64 programs that are static or linked with musl, `#!` scripts, and programs built with the MyOS toolkit, which can draw their own window. [examples/hello-app/hello.c](examples/hello-app/hello.c) is a complete window app in about 30 lines.

Added apps run in a sandbox: they can change only their own folder, cannot read your other files, and have no network unless you allow it. Programs that need glibc, X11, Wayland, GTK, Qt or a GPU do not run, and neither do Windows or macOS programs. See [docs/apps.md](docs/apps.md).

### Packages

`mpkg` installs signed packages from a repository on the disk; there is no online repository yet. Available: `git`, `jq`, `make`, `openssl`, `sqlite3`, `tree`, `hello-mpkg`.

```
mpkg search tree
mpkg install tree
mpkg rollback
```

Signatures and checksums are checked before anything is installed, and an interrupted install is repaired. See [docs/packages.md](docs/packages.md).

### Commands

| | |
|:---|:---|
| **Shell** | Pipes, redirection, background jobs, variables. `help` lists the built-in commands. For loops and scripts use `ash` |
| **Files** | `ls cat cp mv rm mkdir rmdir touch head tail grep sort uniq wc diff tee hexdump edit mount umount sync myfs myos-install` |
| **System** | `ps top free uptime kill date time uname poweroff reboot` |
| **Network** | `netctl ifconfig dhcp ping nslookup netstat nc wget` |
| **AI** | `ask agentctl agentrun agentd undoctl memctl modelctl intentctl` |
| **Apps** | `appctl mpkg startdesktop wmctl screenshot view paint play beep` |
| **Languages** | `lua python3 python` (MicroPython) `tcc sqlite3 git make jq` |
| **BusyBox** | About 300 more commands with `busybox <name>` or in `ash` |

`/proc` shows the state of the system, for example `/proc/meminfo`, `/proc/partitions`, `/proc/net/tcp` and `/proc/agents/log`.

## How it works

```mermaid
flowchart TD
    subgraph Host["Your computer"]
        Bridge["hostbridge.py, holds the API key"]
        Model["Claude or an OpenAI-compatible server"]
        Bridge <--> Model
    end

    subgraph User["MyOS programs"]
        You["You: desktop, ask, shell"]
        Agent["Agents, confined"]
        Bus["intentd: bus for skills and approvals"]
        Daemons["skilld files · netd network · memd memory · indexd search · agentd teams"]
        ModelD["modeld: model queue and tokens"]
    end

    subgraph Kernel["MyOS kernel"]
        Gate["Agent checks: paths, programs, network, budgets"]
        Log["Audit log"]
        Core["Processes, memory, file systems, TCP/IP, drivers"]
    end

    You --> Agent
    Agent <--> Bus
    Bus <--> Daemons
    Bus <--> ModelD
    ModelD <-->|serial port| Bridge
    Agent -->|system calls| Gate
    Daemons -->|with the caller's rights| Gate
    Gate --> Core
    Gate --> Log
```

When you ask for something:

1. `ask` or the Assistant starts an agent with a fixed set of rights.
2. The agent sends the conversation to the model through `modeld`, which counts the tokens.
3. The model asks for a skill, such as `fs.read`. The bus checks that this agent may call it, and stops sensitive ones until you approve.
4. `skilld` does the file work in a process that has the *agent's* rights, so the kernel checks each file once more.
5. The result goes back marked as untrusted data, and the call is in the audit log.

### Skills

| Prefix | Skills | Provided by |
|:---|:---|:---|
| `fs.` | `list read write mkdir move delete history`; `search index_status` | `skilld`; `indexd` |
| `sys.`, `app.` | `time meminfo processes`; `list open` | `skilld` |
| `agent.` | `spawn wait result` | `agentd` |
| `mem.` | `put get search list forget stats` | `memd` |
| `net.` | `http resolve status` | `netd` |
| `ui.` | `list_windows get_tree act focus_window launch wait` | `uibridge` |
| `model.` | `complete embed status` | `modeld` |

`intentctl list` shows them, and `intentctl call sys.time` calls one. Your own programs can add skills with [`libintent`](docs/intent_bus.md).

### Kernel

- Preemptive scheduler for one processor, 100 Hz tick with precise sleeps in between, threads, signals, futexes
- Programs read the clock without a system call
- 4-level paging, memory on demand, copy-on-write `fork`, up to 16 GB of RAM; the disk cache uses free memory and gives it back
- Boots through BIOS or UEFI with GRUB; the small build has its own boot sector
- Pipes, Unix sockets, shared memory, pseudo terminals, `epoll`, `eventfd`, `timerfd`, `signalfd`
- Drivers and file systems register themselves: add one C file and rebuild
- Up to 128 processes and 32 agents

## Security

The rule behind MyOS: **a model can always be tricked, so safety must not depend on it.** Text in a web page may talk an agent into anything, but the agent still cannot leave the limits you set.

| Protection | Enforced by |
|:---|:---|
| Files, programs and sockets an agent may use. Everything else is denied | Kernel |
| Limits on CPU time, memory, processes, open files, tokens and network bytes | Kernel |
| Five system call profiles: `standard`, `readonly-research`, `no-network`, `no-exec`, `strict` | Kernel |
| No direct network access without a special right | Kernel |
| Undo records, approvals and system settings are out of reach for every agent | Kernel |
| Ctrl+Alt+Esc pauses all agents; `netctl killswitch on` cuts the network | Kernel |
| Web requests only to allowed domains, not to private addresses | `netd` |
| Sensitive calls wait for you. Agents cannot approve them | `intentd`, `wm` |
| API keys stay outside MyOS | Host bridge |

**Audit log.** `/proc/agents/log` records what agents do and what was denied. Each entry contains the SHA-256 hash of the one before, so a changed entry shows. It is kept in kernel memory and holds roughly the latest 440 entries.

**Kernel hardening.** NX, SMEP, SMAP, no memory that is both writable and executable for agents, random addresses for programs, guard pages under kernel stacks. The kernel's own address is not randomized.

**Information flow (experimental).** The kernel labels data from the network and passes the label on through pipes, sockets and files in memory (`/run`, `/dev/shm`). A tainted agent cannot open direct connections. Regular files and shared memory are not covered yet: [docs/flow_control.md](docs/flow_control.md).

**Known gaps.** An agent that may contact a domain can send data to it. Undo covers only changes made through skills, not files that a program writes itself. There are no user accounts: everything outside an agent has full rights. Read the full [security model](docs/security_model.md).

## Linux programs

MyOS uses the Linux x86-64 system call interface, so many Linux programs run without changes. It implements 177 Linux system calls, and 24 of its own for agents and the system.

| Program | Result inside MyOS |
|:---|:---|
| CPython 3.12.8 | 1400 of 1538 tests in a chosen set pass, 31 fail, 107 are skipped |
| BusyBox 1.36.1 | 892 of 936 upstream tests pass (912 on Linux with the same file) |
| Git 2.47.1, SQLite 3.47.2, GNU Make 4.4.1, jq 1.7.1 | Work; tested with common operations |
| TCC 0.9.28rc | Builds C projects, and itself, inside MyOS |
| Go 1.23.6, Rust 1.83.0 | Programs built elsewhere run: threads, network, child processes |
| Lua 5.4.6, MicroPython, OpenSSL 3.4.0, llama.cpp | Work |

Static programs and those linked with musl run. glibc is not supported. The test numbers were measured for v0.10.0; details are in [docs/linux_compat.md](docs/linux_compat.md).

## Drivers

| Kind | Supported |
|:---|:---|
| Disks | virtio, ATA, SATA (AHCI), NVMe, SD cards, USB sticks; MBR and GPT partitions |
| USB | xHCI controllers, hubs, keyboard, mouse, tablet, storage; plug in and out while running |
| Network | virtio, Intel e1000 and e1000e, Realtek RTL8139, AMD PCnet |
| Sound | AC97 playback |
| Other | PS/2 keyboard and mouse, framebuffer, serial ports, clock, ACPI power off, virtio-rng |

There is no Wi-Fi, Bluetooth, GPU acceleration, battery or sleep support.

## File systems

| Access | Types |
|:---|:---|
| Read and write | FAT32 (the system disk of a release), FAT16, [MyFS](docs/myfs.md), ext2, exFAT, tmpfs, overlay |
| Read only | ext3, ext4, ISO 9660, SquashFS (gzip), Minix, cramfs, romfs |
| Virtual | procfs, devfs |

```
mount /dev/sda1 /mnt              the type is found automatically
mount /home/backup.img /mnt       image files work too
umount /mnt
```

### MyFS

MyFS is the file system of MyOS itself: copy-on-write, with a checksum for every block, snapshots that take no time, owners, permissions and attributes. After a power cut it has exactly the state after one of the operations, without a repair. `myos-install` puts MyOS with MyFS on a disk of its own, which then starts through BIOS or UEFI:

```
myos-install /dev/nvme0n1         overwrites the whole disk, after a question
myfs snapshot / root before       keep the present state of all files
myfs scrub /                      read everything and compare the checksums
```

Files on FAT can be up to 4 GB. The limits of each driver, and how to write your own, are in [docs/drivers.md](docs/drivers.md).

## Networking

The kernel has its own Ethernet, ARP, IPv4, ICMP, UDP and TCP code. There is no IPv6.

```
netctl dhcp                                                   address from the router
netctl static 192.168.1.20 255.255.255.0 192.168.1.1 1.1.1.1  fixed address
netctl killswitch on                                          cut all traffic
```

Agents reach the web through the gateway `netd`. It allows only the sites in the agent's own rights, blocks private addresses, limits size and rate, can add a secret that the agent never sees, and marks every answer as untrusted. For now only a program can grant sites, through `agent_create()`; `agentctl` has no option for it, and agents without a grant reach none. See [docs/networking.md](docs/networking.md) and [docs/netd.md](docs/netd.md).

## Performance

Measured with the same program, disk image and virtual machine in both systems. Linux runs without its protections against processor bugs, because MyOS has none either.

<!-- performance -->
AMD Ryzen 7 6800HS with Radeon Graphics, QEMU 10.2.1, KVM inside WSL 2, one virtual processor, 1 GB, 2027-01-01.

| | MyOS | Linux (Alpine, `mitigations=off`) | |
|:---|---:|---:|:---|
| System call that does nothing | 168 ns | 49 ns | 3.4 times slower |
| Read the clock | 21 ns | 24 ns | 1.1 times faster |
| Sleep 1 ms | 1335.4 µs | 1121.9 µs | 1.2 times slower |
| Switch between two processes | 1020 ns | 1120 ns | 1.1 times faster |
| fork and wait | 37.7 µs | 36.0 µs | equal within noise |
| fork, exec and wait | 60.9 µs | 86.6 µs | 1.4 times faster |
| Create a thread and join it | 25.3 µs | 13.6 µs | 1.9 times slower |
| First use of a page of memory | 585 ns | 770 ns | 1.3 times faster |
| First use of a page of a file | 1179 ns | 91 ns | 13.0 times slower |
| Pipe, 1 MB pieces | 17,038 MB/s | 8,697 MB/s | 2.0 times faster |
| Unix socket, 64 KB pieces | 17,300 MB/s | 9,699 MB/s | 1.8 times faster |
| TCP inside the machine, 64 KB pieces | 1,654 MB/s | 5,069 MB/s | 3.1 times slower |
| TCP round trip inside the machine | 3566 ns | 5922 ns | 1.7 times faster |
| Read a file from start to end | 8,909 MB/s | 17,576 MB/s | 2.0 times slower |
| Read a file at random places, 4 KB | 5,244 MB/s | 12,112 MB/s | 2.3 times slower |
| Write a file from start to end | 376 MB/s | 5,453 MB/s | 14.5 times slower |
| Write a file at random places, 4 KB | 46 MB/s | 5,069 MB/s | 110.2 times slower |
| epoll with one descriptor | 897 ns | 311 ns | 2.9 times slower |
| Start of the machine to the prompt | 0.74 s | 0.67 s | 1.1 times the time |
| Memory in use at the prompt | 17 MB | 129 MB | 7.7 times less |
<!-- /performance -->

**Where MyOS is slower:**

- **Writing files.** MyOS sends large writes to the disk at once and lets at most 2 MB wait, so that a crash costs little. Linux keeps them in memory for up to half a minute.
- **System calls.** Each one runs in C code that saves everything and returns the slow way (`iretq`).
- **Many open files or processes.** A program can have 128 files open, and there are 128 places for processes and threads. Linux has no such limits here.
- **One processor.** MyOS uses only one, whatever the machine has.

All numbers, the method, what was improved and how, budgets, and the tools `trace` and `prof` are in [docs/performance.md](docs/performance.md). The raw samples are in [`bench_results/`](bench_results).

## Memory use

| | Normal build | Small build (`make TINY=1`) |
|:---|---:|---:|
| Smallest size that works | 16 MB | **1.25 MB** |
| In use at the shell prompt | 12.9 MB with 16 MB of RAM | 0.66 MB |
| Suggested | 256 MB for text, 512 MB for Python, Go or packages, 1 GB for the desktop | 2 MB |

At 1.25 MB the limit is the virtual machine's BIOS, which does not start with less. The small build has file commands, FAT, romfs, tmpfs, and agents with the same checks and audit log. It leaves out the network, screen, keyboard and all daemons, and uses the serial port. Its `ask` command works through the host bridge. Measurements: [docs/tiny.md](docs/tiny.md).

## Local models

With the llama.cpp add-on, a model can run inside MyOS on the CPU, without internet. MyOS does not download models itself. Get the file on your computer, using the address in [`userland/data/models.d/`](userland/data/models.d), and copy it to the disk image while MyOS is shut down:

```bash
mcopy -i disk.img qwen2.5-0.5b-instruct-q4_k_m.gguf ::/var/models/
```

Then `modelctl list` shows it as installed, and `modelctl verify qwen2.5-0.5b` checks it. Give the virtual machine 4 GB (`MYOS_MEM=4096 make run-desktop`). A processor with AVX2 is much faster.

| Model | Size | Speed measured with KVM, one thread |
|:---|---:|---:|
| SmolLM2 135M | 101 MB | 75 tokens/s |
| Qwen2.5 0.5B | 469 MB | 12.6 tokens/s |
| Qwen2.5 1.5B, Llama 3.2 3B | 1.1 GB, 2.0 GB | not measured |

**Local models can chat, but the assistant cannot use tools with them.** Qwen2.5 0.5B got 25 of 30 scripted tool calls right, but only 3 of 100 on harder tasks. Results: [docs/model_daemon.md](docs/model_daemon.md).

## Demos

```bash
make demo-codeint
```

An agent gets Python code from a scripted model and runs it on a sales table in a sandbox without network. Then ten attacks are tried: reading and writing outside its folders, opening the network, loading a foreign library, writable executable memory, starting many processes, an endless loop, killing another program, using up memory, and flooding the output. Each must be stopped, and the audit log must verify. It needs the CPython add-on and about 4 GB of free space in the temporary folder (`TMPDIR=/var/tmp make demo-codeint` uses another one). The transcript is in `demo_recordings/`.

`make demo-organizer`, `demo-researcher` and `demo-redteam` currently only boot MyOS and save its log and screenshots. Their pages in [`demo/`](demo) have commands that you can type to see each protection at work.

## Tests

```bash
./tools/test_boot.sh                       # everything; needs all the add-ons
MYOS_SESSIONS="16 33" ./tools/test_boot.sh # only some sessions
```

The suite starts MyOS in QEMU many times and checks it from outside. The last full run passed every session in about 4 minutes with KVM.

| Sessions | Cover |
|:---|:---|
| 1 to 15 | Shell, files, pipes, jobs, time, C library, graphics, clean shutdown, long file names |
| 16 to 21 | Agents, intent bus, models, desktop control, memory, network and TLS |
| 22 to 25 | 64-bit mode, UEFI, more than 4 GB of RAM, Linux programs, threads, dynamic linking |
| 26 to 30 | Python, Go, Rust and Git; large disks; local models; packages; information flow |
| 31 to 33 | Assistant from question to file; desktop and app sandbox; all drivers and file systems, undo, teams, small build |

Other checks:

| Command | Checks |
|:---|:---|
| `tools/mutation_check.sh` | Turns off 50 protections one at a time; the tests must notice each |
| `tools/canary_bugs.sh` | Adds 8 bugs on purpose; the tests must find each |
| `python3 tools/syscall_policy_audit.py` | Every system call has a security rule |
| `python3 tools/test_sysfuzz.py`, `tools/packet_fuzz.py` | Random system calls and network packets |

GitHub builds MyOS and runs a shorter set for each pull request into `main`, and the full suite every night.

## Limits

- Tested only in QEMU, never on a real computer
- One processor core, and one user
- The system disk of a release is FAT: no owners and no permissions, and symbolic links are small files that only MyOS understands. With MyFS they are stored, but permissions are not enforced yet
- No glibc, so most ready-made Linux desktop programs do not run
- No web browser, IPv6 or Wi-Fi
- DHCP addresses are not renewed
- After a power cut a FAT disk may need a check with `fsck.fat`; MyFS does not
- The ATA driver sees only the first 512 MB of a disk; use virtio, SATA or NVMe for the 4 GB image

## Source layout

| Folder | Contents |
|:---|:---|
| [`boot/`](boot) | Start-up code, interrupt entry, linker script |
| [`src/`](src) | Kernel; [`drivers/`](src/drivers), [`fs/`](src/fs) and [`net/`](src/net) inside |
| [`libmyos/`](libmyos) | System library and headers for MyOS programs |
| [`userland/`](userland) | Shell, commands, daemons, desktop, apps, and libraries for windows, graphics, JSON, TLS and the bus |
| [`tools/`](tools) | Build scripts, host bridge, tests |
| [`ports/`](ports) | Package recipes |
| [`examples/`](examples), [`demo/`](demo) | Example app, demos |
| [`docs/`](docs) | Documentation and raw test results |

## Documentation

| Topic | Read |
|:---|:---|
| Using it | [Assistant](docs/assistant.md) · [Apps](docs/apps.md) · [Packages](docs/packages.md) · [Demos](docs/demos.md) |
| Agents | [Kernel agents](docs/agents.md) · [Undo, teams, standing agents](docs/agentic.md) · [Intent bus](docs/intent_bus.md) · [Models](docs/model_daemon.md) · [Memory and search](docs/agent_memory.md) · [Desktop control](docs/agent_desktop.md) |
| Security | [Security model](docs/security_model.md) · [Information flow](docs/flow_control.md) · [Network gateway](docs/netd.md) |
| System | [Drivers and file systems](docs/drivers.md) · [Small build](docs/tiny.md) · [Memory](docs/memory.md) · [IPC](docs/ipc.md) · [Networking](docs/networking.md) · [Linux compatibility](docs/linux_compat.md) · [Performance](docs/performance.md) |
| Graphics | [Graphics](docs/graphics.md) · [Windows](docs/window_system.md) |
| Project | [Roadmap](docs/ROADMAP.md) · [Test sessions](docs/testing.md) · [Porting notes](docs/porting_notes.md) |

Each page says at its top which version it was checked against, or that it is historical. `tools/check_docs.py` checks this, and CI runs it.

## Contributing

Bug reports and pull requests are welcome. Start with the [contributing guide](CONTRIBUTING.md), the [code of conduct](CODE_OF_CONDUCT.md) and the [good first issues](docs/ROADMAP.md#-good-first-issues-for-new-contributors). Report security problems as described in [SECURITY.md](SECURITY.md).

## Related work

Some ideas follow other open work: scheduling model calls from *AIOS* ([arXiv 2403.16971](https://arxiv.org/abs/2403.16971)), agents on a schedule from [*OpenFang*](https://github.com/RightNow-AI/openfang), and rolling back what agents did from *Crab* ([arXiv 2604.28138](https://arxiv.org/abs/2604.28138)) and *DeltaBox* ([arXiv 2605.22781](https://arxiv.org/abs/2605.22781)). Those two restore a whole sandbox with its running programs; MyOS takes back changes to files. The code is our own.

## License

MyOS is under the [MIT License](LICENSE). It includes Newlib, Lua, BearSSL, stb and other open-source software under their own licenses: see [THIRD_PARTY.md](THIRD_PARTY.md).
