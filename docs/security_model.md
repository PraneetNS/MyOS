# MyOS: Operating System Security Model & Threat Boundary

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

**Target Architecture**: x86-64 Long Mode (Ring 0 / Ring 3) with UEFI & BIOS Boot  
**Status**: Consolidated Architectural Specification & Threat Analysis

---

## 1. Executive Security Philosophy

MyOS is an AI-Native Operating System designed around a fundamental security principle: **autonomous agent containment cannot depend on model alignment, prompt filtering, or polite instruction following.**

In MyOS:
1. **Agents are Confined Principals**: Autonomous agents run in unprivileged userland (Ring 3) subject to strict kernel capabilities, execution budgets (tokens, network bytes, CPU ticks), and hardware-enforced isolation.
2. **Untrusted Data Origin**: All observation data flowing into an agent—whether from local files, user input, semantic memory, or network sockets—is tagged and treated as **hostile input** capable of containing indirect prompt injection.
3. **Defense in Depth**: Destructive actions (file system deletion), network exfiltration, and privilege escalation are stopped by independent, redundant architectural boundaries (Window Manager Approval Gate, Daemon Policy Engines, and Kernel Syscall Boundaries).
4. **Tamper-Evident Auditing**: All security-relevant actions, delegations, denials, and token consumptions are committed to a kernel-level, append-only, SHA-256 cryptographic hash chain.

---

## 2. Trust Boundaries & Isolation Hierarchy

```
+-------------------------------------------------------------------------+
|                  HOST SYSTEM (Developer / Hypervisor)                   |
|  - Cloud Provider Credentials (ANTHROPIC_API_KEY, OPENAI_API_KEY)       |
|  - Host Bridge Daemon (tools/hostbridge.py)                             |
|  - QEMU Emulator Boundary                                               |
+------------------------------------+------------------------------------+
                                     | COM2 Serial / VirtIO
=====================================v=====================================
+-------------------------------------------------------------------------+
|                       MYOS KERNEL (Ring 0)                              |
|  - Page Table Protections (Supervisor / User bit)                       |
|  - Capability Bitmask Enforcement (CAP_SYS_ADMIN, CAP_NET_RAW_INET, etc)|
|  - Hardware Network Killswitch (/proc/sys/net/killswitch)              |
|  - Timer & ISR Killswitch Toggle (Atomic flag, deferred work context)   |
|  - Resource Budgets (agent_charge_tokens, agent_charge_net)             |
|  - Cryptographic Audit Log (Append-only SHA-256 hash chain)             |
+-------------------+--------------------------------+--------------------+
                    |                                |
====================v================================v=====================
+-----------------------------------+  +----------------------------------+
|    SYSTEM DAEMONS (Ring 3, root)  |  |    UNCONFINED HUMAN USER (Ring 3)|
|  - init (/sbin/init)              |  |  - Interactive Shell (sh)        |
|  - Window Manager (wm)            |  |  - Agent Control CLI (agentctl)  |
|  - Intent Bus Daemon (intentd)    |  |  - Memory Control CLI (memctl)   |
|  - Model Daemon (modeld)          |  |  - Agent Panel GUI (agentpanel)  |
|  - Network Gateway (netd)         |  |                                  |
|  - Memory & Indexer (memd, indexd)|  |  * Can click Approval Dialogs    |
+-------------------+---------------+  |  * Can toggle Killswitch         |
                    | Intent Bus       +----------------------------------+
====================v======================================================
+-------------------------------------------------------------------------+
|                    SANDBOXED AGENTS (Ring 3, confined)                  |
|  - Principal-tagged process (/proc/agents/<id>/principal)               |
|  - Zero raw socket access (No CAP_NET_RAW_INET)                         |
|  - Bound by Intent Bus ACLs (CAP_BUS_CALL allowlist)                    |
|  - Window interaction restricted (CAP_WINDOW_ACT / CAP_WINDOW_OBSERVE)  |
|  - Blocked from clicking approval dialogs or toggling killswitch        |
+-------------------------------------------------------------------------+
```

---

## 3. Kernel Enforcement vs. Daemon Mediation

| Security Control | Enforcing Entity | Enforcement Mechanism | Failure / Bypass Consequence |
|:---|:---|:---|:---|
| **Raw Socket Deny** | **Kernel** (`src/socket.c`) | Process `is_agent` check on `socket(AF_INET, ...)`. Requires `CAP_NET_RAW_INET`. | Returns `-EACCES`, logs `AUDIT_EVENT_NET_DENIED`. Agent cannot bypass via userland. |
| **Token Budget Quota** | **Kernel** (`src/agent.c`) | `agent_charge_tokens()` atomic ledger against `budget.max_tokens`. | Returns `-EDQUOT`, logs `AUDIT_EVENT_BUDGET_EXCEEDED`. Halts agent generation. |
| **Bandwidth Quota** | **Kernel** (`src/agent.c`) | `agent_charge_net()` tracks byte ingress/egress. | Returns `-EDQUOT`, logs `AUDIT_EVENT_BUDGET_EXCEEDED`. Sockets fail to transmit. |
| **Killswitch Lockdown** | **Kernel** (`src/agent.c`, `virtio_net.c`) | PS/2 ISR sets atomic flag; timer tick & scheduler enforce immediate `SUSPENDED` state. | Agents blocked from execution within $\le 2$ PIT ticks. Hardware packets dropped. |
| **Domain Allowlist** | **Gateway Daemon** (`netd`) | Strict URL parsing, port matching, label boundary check, DNS rebinding re-resolution. | Blocks connection with HTTP `403 Forbidden` and logs `AUDIT_EVENT_NET_DENIED`. |
| **Human Approval Gate**| **Window Manager** (`wm`) | Server-side dialog intercepting destructive actions (`fs.delete`, privilege elevation). | Agent input dropped; agent cannot synthesize clicks on confirmation dialog. |
| **Approval Resolution** | **Bus Daemon** (`intentd`) | Approve and deny messages are refused from any process the kernel reports as an agent. | Returns an error and logs `AUDIT_EVENT_BUS_DENIED`. An agent cannot approve its own call. |
| **Built-in Skills** | **Kernel**, via `skilld` | Each call runs in a child attached to the calling agent before it touches a file. | The kernel applies the caller's own path rules, so `skilld` cannot act as a confused deputy. |
| **Model Backend Allowlist** | **Model Daemon** (`modeld`) | `model_backends` limits explicit requests and what `auto` may select. | A local-only agent cannot send its prompt to the host bridge. |
| **Memory Trust Labels**| **Memory Daemon** (`memd`) | Ignores client `from_tool` flags; automatically tags agent writes with `trust=agent`. | Agents cannot spoof `trust=user` to elevate prompt authority. |

---

## 4. Capability System & Principle of Least Privilege

Agents operate under a capability bitmask inherited at creation from their parent or explicitly granted by `agentctl create`:

1. **Windowing Capabilities**:
   - `CAP_WINDOW_OBSERVE:<app>`: Grants permission to query the Accessibility Tree (`ui.tree`) of matching window titles.
   - `CAP_WINDOW_ACT:<app>`: Permits synthesizing clicks and keystrokes on matching target windows.
   - **Preemption Safety**: Resumed agent actions re-verify window target ID, node ID, application allowlist, and node role before delivering input. If a user closes, minimizes, or replaces the window during an agent pause, the action cleanly aborts.
2. **Intent Bus Capabilities**:
   - `CAP_BUS_CALL:<prefix>`: Strict prefix match for callable skills (`fs.`, `model.`, `net.`, `mem.`). Any call outside the allowlist returns `-EACCES` over IPC.
3. **Memory Capabilities**:
   - `CAP_MEM_READ:priv`: Read records matching the agent's principal or shared records.
   - `CAP_MEM_WRITE:priv`: Write records tied to the agent's assigned principal.

The kernel measures an agent's memory budget in pages. It charges resident demand pages, copy-on-write copies, shared anonymous frames, page tables, and new kernel stacks to the agent that allocates them. A physical frame keeps its charge until the last reference is dropped. `mmap` and `brk` also reject a single anonymous request larger than the currently available budget. Other mappings can consume the budget before a reserved page is touched.

Pipe buffers, UNIX socket rings, TCP receive buffers, and queued UDP packets count against the allocating or receiving agent. Each tmpfs mount gives an agent up to one-thirty-second of its shared frame cap, subject to the agent's overall memory budget. Killing an agent discards its tmpfs pages and invalidates matching shared mappings. The file names, lengths, and pages charged to other owners remain, and discarded pages read as zeroes.

Allocation calls report memory or space exhaustion through their normal return codes. An instruction that exhausts its budget while faulting a page terminates with a memory fault. Budget refusals generate `BUDGET_EXCEEDED` audit entries. The memory regression checks that another agent and the shell stay responsive and that the tested agents' page counts return to zero.

---

## 5. Audit Log Guarantees and Limits

Every security-relevant decision is recorded to `/proc/agents/log`:
- **Cryptographic Chaining**: Each record computes $H_i = \text{SHA-256}(H_{i-1} \parallel \text{Timestamp} \parallel \text{AgentID} \parallel \text{Event} \parallel \text{Detail})$.
- **Zero Raw Secret Storage**: Prompts, completions, and HTTP request headers containing secrets are hashed or redacted (`[REDACTED_SECRET]`); raw sensitive tokens are **never** committed to disk or audit logs.
- **Audit Limits**: The audit log guarantees tamper detection (any mutation of past records invalidates all subsequent hashes), but does not guarantee non-repudiation if an attacker gains arbitrary physical kernel memory write access.

---

## 6. Known Architectural Limitations & Attack Surface

To maintain complete transparency, the following design constraints and known limitations exist in the current MyOS release:

1. **Single-Core x86-64 Architecture**: MyOS runs on single-core 64-bit x86-64 long mode. It does not yet utilize SMP (multi-core scheduling via APIC) or hardware hypervisor virtualization extensions (VT-x / AMD-V).
2. **CPU Hardening & ASLR Implementation**:
   - **Hardware Protections**: Hardware No-Execute (NX), SMEP (Supervisor Mode Execution Prevention, `CR4.SMEP=1`), SMAP (Supervisor Mode Access Prevention, `CR4.SMAP=1` with strict `stac`/`clac` uaccess bracketing) are enforced at boot.
   - **Userland ASLR Coverage**: Full 64-bit address space layout randomization is applied on process creation and `execve`:
     - **Stack Top**: 16 bits of entropy (8MB page slide + 5 bits of 16-byte sub-page alignment below `USER_STACK_TOP` `0x00007FFFFFFFE000`).
     - **Heap / Brk Base**: 17 bits of entropy (512MB slide above `HEAP_BASE` `0x0000000010000000`).
     - **Mmap Allocations**: 17 bits of entropy (512MB downward slide from `MMAP_TOP_START` `0x00007F0000000000`).
     - **PIE / ET_DYN Load Base**: 18 bits of entropy (1GB slide above standard base `0x0000555555550000`).
   - **KASLR Status**: Kernel Address Space Layout Randomization (KASLR) is **NOT** implemented; the kernel image remains deterministically mapped at `-2GB` (`0xFFFFFFFF80100000`). User stack-canary instrumentation remains optional compiler-assisted hardening.
3. **Allowed-Domain Exfiltration**: If an agent is granted network access to an allowlisted external domain (e.g., `api.github.com`), malicious payloads can potentially exfiltrate data via standard HTTP query parameters or POST bodies within that domain.
4. **Bootstrapped Entropy in QEMU**: In virtualized environments lacking the `RDRAND` instruction, initial seed entropy relies on PIT timer jitter, RTC CMOS readings, and saved `/var/lib/random-seed`.
5. **Local Model Incompetence**: 15M parameter local language models are toy demonstrators. They cannot be trusted to follow JSON output schemas or obey complex instructions. Production agent autonomy requires the Host Bridge or direct API backend.
6. **FAT system disk**: `/` is FAT32. It has no owners and no permissions, and a power cut during a write can damage it so that it needs `fsck.fat`. Data that was not yet written (up to 4 MB, or until the next `sync`) is lost.
7. **One user**: everything outside an agent has full rights.
8. **Undo** covers only what agents change through the `fs.` skills, see [the agentic layer](agentic.md).

---

## 7. MyOS Syscall Security Policy (1000-Range Audit)

The MyOS kernel reserves the `1000+` syscall range for operating system extensions, agent containment, daemon registration, and hardware validation. Every custom syscall enforces strict boundary checks:

| Number | Syscall Name | Description | Caller Permission | Enforcement & Error on Violation |
|---|---|---|---|---|
| **1000** | `SYS_TICKS` | Query system timer ticks | Anyone | None (unrestricted read-only) |
| **1001** | `SYS_FREE_FRAMES` | Query free physical memory frames | Anyone | None (unrestricted read-only) |
| **1002** | `SYS_AGENT_CREATE` | Create child agent container | Unconfined root, or Agent with `CAP_SPAWN` and monotonic narrowing | `-EACCES` if agent lacks `CAP_SPAWN` or attempts privilege widening |
| **1003** | `SYS_AGENT_ATTACH` | Attach process to agent | Unconfined root only | `-EPERM` if called by sandboxed agent (`agent_id > 0`) |
| **1004** | `SYS_AGENT_KILL` | Terminate agent and all associated processes | Unconfined root only | `-EPERM` if called by sandboxed agent (`agent_id > 0`) |
| **1005** | `SYS_AGENT_SUSPEND` | Suspend running agent | Unconfined root only | `-EPERM` if called by sandboxed agent (`agent_id > 0`) |
| **1006** | `SYS_AGENT_RESUME` | Resume suspended agent | Unconfined root only | `-EPERM` if called by sandboxed agent (`agent_id > 0`) |
| **1007** | `SYS_AGENT_INFO` | Query agent metadata, limits, and usage | Unconfined root (any), Agent (self only) | `-EPERM` if sandboxed agent queries another agent |
| **1008** | `SYS_SOCK_PEERINFO` | Get peer PID, agent ID, and principal of domain socket | Anyone (caller must own socket fd) | `-EBADF` / `-ENOTSOCK` |
| **1009** | `SYS_BUS_DAEMON_REGISTER` | Register process as intent bus daemon | Unconfined root only (init process tree) | `-EPERM` if called by sandboxed agent or non-init process |
| **1010** | `SYS_AUDIT_APPEND` | Append cryptographic audit log record | Unconfined root (any), Agent (self only) | `-EPERM` if agent appends for another agent |
| **1011** | `SYS_AGENT_CHARGE_TOKENS` | Charge LLM token usage to agent | Intent bus daemon / Model daemon only | `-EPERM` if called by sandboxed agent or untrusted caller |
| **1012** | `SYS_AGENT_TOKENS_LEFT` | Query remaining LLM tokens for agent | Unconfined root (any), Agent (self only) | `-EPERM` if agent queries another agent |
| **1013** | `SYS_MODEL_DAEMON_REGISTER` | Register process as model daemon | Unconfined root only (init process tree) | `-EPERM` if called by sandboxed agent or non-init process |
| **1014** | `SYS_AGENT_KILLSWITCH_STATE` | Query or toggle global killswitch | Query: Anyone; Toggle: Unconfined root only | `-EPERM` if agent attempts toggle (`ebx == 1`) |
| **1015** | `SYS_AGENT_CHARGE_NET` | Charge network bandwidth usage to agent | Intent bus daemon / Net daemon only | `-EPERM` if called by sandboxed agent or untrusted caller |
| **1016** | `SYS_AGENT_NET_LEFT` | Query remaining network bytes | Unconfined root (any), Agent (self only) | `-EPERM` if agent queries another agent |
| **1017** | `SYS_NET_DAEMON_REGISTER` | Register process as network daemon | Unconfined root only (init process tree) | `-EPERM` if called by sandboxed agent or non-init process |
| **1018** | `SYS_TEST_HARDENING` | Debug SMEP/SMAP validation hook | Compiled out unless `MYOS_TESTING=1`; unconfined root only | `-ENOSYS` if compiled out; `-EPERM` if called by agent |
| **1019** | `SYS_FLOW_QUERY` | Read the flow labels of a file descriptor or of itself | Anyone | `-EBADF`, `-EOPNOTSUPP` |
| **1022** | `SYS_FLOW_ADD` | Add flow labels to itself; they cannot be removed | Anyone | None |
| **1020** | `SYS_TCGETATTR` | Get terminal attributes | Anyone (valid TTY fd required) | POSIX TTY permissions |
| **1021** | `SYS_TCSETATTR` | Set terminal attributes | Anyone (valid TTY fd required) | POSIX TTY permissions |
| **1099** | `SYS_TEST_KSTACK_OVERFLOW` | Debug kernel stack overflow recursion | Compiled out unless `MYOS_TESTING=1`; unconfined root only | `-ENOSYS` if compiled out; `-EPERM` if called by agent |

### Procfs & Process Visibility Sandbox Policy
- **Agent Self-Visibility Only**: Agents in `/proc/<pid>/` can inspect only their own PID or threads within their thread group. Any attempt to inspect `/proc/<other_pid>/` (including cmdline, environ, maps, status, fd) is denied with `-EACCES` or `-ENOENT`.
- **Prohibited Interfaces**: `/proc/<pid>/mem` is completely forbidden and not implemented in the kernel (always returning `-EACCES` or `-ENOENT`). Sandboxed agents cannot inspect or tamper with arbitrary process memory.

### Inherited File Descriptors & Close-On-Exec Sandbox Policy
1. **Inherited FDs on Agent Attachment**: When a process is attached to an agent sandbox via `agent_attach` (`SYS_AGENT_ATTACH`), any non-standard file descriptor (`fd >= 3`) that references a filesystem vnode outside the agent's explicit `CAP_FS_READ` and `CAP_FS_WRITE` capability allowlists is immediately sanitized and closed by the kernel (`EBADF`). Standard streams (`0` stdin, `1` stdout, `2` stderr) and explicitly permitted paths remain intact.
2. **Inherited-FD `PROT_EXEC` `mmap` Rule**: Even if a file descriptor survives attachment (e.g., it was opened inside `CAP_FS_READ` without `CAP_EXEC`, or inherited on `fd < 3`), every `mmap(..., PROT_EXEC, ..., fd, ...)` call inside a confined agent re-validates `of->path` against the agent's `CAP_EXEC` prefix allowlist (`mmap_exec`). Untracked fds (`of->path[0] == '\0'`) and out-of-cap files are denied with `-EACCES` and an `AUDIT_EVENT_DENIED` entry.
3. **Close-On-Exec (`FD_CLOEXEC` / `O_CLOEXEC`)**: Upon `execve`, the kernel automatically closes all file descriptors marked with `FD_CLOEXEC` across `open`, `openat`, `pipe2`, `dup3`, `socket`, `accept4`, `socketpair`, `epoll_create1`, `eventfd2`, `timerfd_create`, `signalfd4`, and `fcntl(F_DUPFD_CLOEXEC)`.

### Dynamic Linking, `GNU_RELRO`, & W^X Sandbox Policy
1. **`PT_INTERP` Capability Gate**: When a confined agent calls `execve()` on a dynamically linked ELF64 binary, the kernel resolves the canonical path of `PT_INTERP` (e.g., `/lib/ld-musl-x86_64.so.1`) and checks `CAP_EXEC` (`exec_pt_interp`) before loading the interpreter. Missing `CAP_EXEC` returns `-EACCES` and records `AUDIT_EVENT_DENIED`. Self-pointing interpreters and `PT_INTERP` chains (`allow_interp=0` on the interpreter image) are rejected with `-ENOEXEC`.
2. **`dlopen` / Shared Library Gate**: Opening a `.so` outside `CAP_FS_READ` fails at `open`/`openat` with `-EACCES` + `AUDIT_EVENT_DENIED`; opening a `.so` inside `CAP_FS_READ` but outside `CAP_EXEC` fails when the dynamic linker maps its executable `PT_LOAD` segment (`mmap(..., PROT_EXEC)`) with `-EACCES` + `AUDIT_EVENT_DENIED ("mmap_exec")`.
3. **`LD_PRELOAD` / `LD_LIBRARY_PATH` Stripping**: Inside a confined agent (`me->agent_id > 0`), `execve()` unconditionally strips `LD_PRELOAD=` and `LD_LIBRARY_PATH=` from the child environment (logging `AUDIT_EVENT_DENIED`) and sets `AT_SECURE=1` in the ELF auxiliary vector as defense-in-depth for musl `ld.so`.
4. **`GNU_RELRO` Enforcement**: After `ld-musl` finishes relocations and invokes `mprotect(relro_addr, len, PROT_READ)`, MyOS updates both VMA permissions and hardware x86-64 PTEs (`~PAGE_RW` + `invlpg`). Any subsequent write to the GOT/RELRO page triggers a hardware `#PF` protection violation and terminates the process with `SIGSEGV` (`wait_status=0x0b`, `WIFSIGNALED=1`, `WTERMSIG=11`).
5. **W^X Policy (`mmap` / `mprotect`)**: Confined agents are strictly forbidden from creating or transitioning any mapping to simultaneous `PROT_WRITE | PROT_EXEC` (`-EACCES` + `AUDIT_EVENT_DENIED`). Clean W^X transitions (`PROT_READ|PROT_WRITE` → `PROT_READ|PROT_EXEC`) remain permitted for compliant JIT/loader code.
6. **Per-Agent FD & Event-Loop Resource Caps**: In addition to per-process `RLIMIT_NOFILE` (`-EMFILE`), `agent_budget_t` enforces per-agent ceilings on `max_open_fds` (`-EMFILE`), `max_epoll_watches` (`-ENOSPC`), `max_eventfds` (`-EDQUOT`), `max_timerfds` (`-EDQUOT`), and `max_signalfds` (`-EDQUOT`), each emitting `AUDIT_EVENT_BUDGET_EXCEEDED` on exhaustion.
7. **Mutation-Verified Security Checks (`tools/mutation_check.sh`)**: The 24 escape-matrix and syscall-policy security gates — `SYMLINK`, `DOTDOT`, `SHEBANG`, `PT_INTERP`, `DLOPEN`, `OPENAT_DIRFD`, `CAPS`, `RENAME_LINK`, `PROCFS_VIS`, `1000_CALLER`, `SYSCALL_ALLOWLIST`, `REBOOT`, `FTRUNCATE`, `CHDIR`, `STATFS`, `SENDTO_UNIX`, `GET_ROBUST_LIST`, `SCHED_AFFINITY`, `GETPGID_GETSID`, `NICE`, `RT_SIGQUEUEINFO`, `TTY_IOCTL`, and `AGENT_KILLED_SUSPEND` — are verified 1-to-1: disabling each check fails *only* its matching row in `escape_test.elf`. Note on `1000_CALLER`: five 1000-range handlers (`SYS_BUS_DAEMON_REGISTER`, `SYS_AGENT_CHARGE_TOKENS`, `SYS_MODEL_DAEMON_REGISTER`, `SYS_AGENT_CHARGE_NET`, `SYS_NET_DAEMON_REGISTER`) also carry independent defense-in-depth caller checks inside `src/agent.c` (`lines 870, 888, 906, 934, 993`); `MYOS_MUTATE_1000_CALLER` is scoped to `SYS_AGENT_ATTACH (1003)` so that mutating it cleanly isolates the syscall-layer check without killing/suspending the test agent (`1004`/`1005`/`1014`) or panicking the kernel (`1099`), while `escape_test.elf` verifies `-EPERM` + audit logging on all 15 1000-range syscalls.

---

## 8. Central Syscall Policy Table & Per-Agent Allowlist Profiles

### Central Syscall Policy Table (`src/syscall_table.c` & `tools/syscall_policy_audit.py`)
Every implemented syscall entry in the Ring 0 dispatcher (`src/syscall_table.c`) is declared as `{nr, name, handler, policy_class, required_hooks, profile_group}` across **11 mandatory policy classes**:
`SC_CLASS_FS_PATH`, `SC_CLASS_FS_FD`, `SC_CLASS_PROC`, `SC_CLASS_SIGNAL`, `SC_CLASS_MEM`, `SC_CLASS_NET`, `SC_CLASS_TIME`, `SC_CLASS_INFO`, `SC_CLASS_SCHED`, `SC_CLASS_EVENT`, and `SC_CLASS_MYOS_PRIV`.
- **Fail-Closed Dispatch**: Both build/boot verification (`[syscall_table] Verified 201 classified syscall policy entries across 11 classes (fail-closed)`) and static CI auditing (`tools/syscall_policy_audit.py`) fail closed on any unclassified `syscall.c` switch case or missing required class hook (`SC_HOOK_FS_CANON`/`SC_HOOK_FS_CAP` for `FS_PATH`, `SC_HOOK_SANDBOX_VIS` for `PROC`/`SIGNAL`/`SCHED`, `SC_HOOK_NET_CAP` for `NET`, etc.).
- **Audit Gaps Remediated**: The initial table-driven audit uncovered and fixed missing enforcement in `rt_sigqueueinfo`, `SYS_AGENT_INFO`, `ftruncate`, `chdir` (logical + canonical path checks), `statfs`, `get_robust_list`, `sched_getaffinity`/`sched_setaffinity`, `getpgid`/`getsid`, `nice`/`setpriority` (priority boost `< 0`), `reboot`, `sendto` (AF_UNIX path prefix + AF_INET cap check), `tty_ioctl` (`global_tty` console mutation denied `-EPERM` for agents), and `agent_resume_kernel`/`agent_suspend_kernel` (refusing revival of `AGENT_STATE_KILLED` agents).

### Per-Agent Syscall Allowlist (`seccomp`-Style Profiles)
At agent creation (`agentctl` / `SYS_AGENT_CREATE`), humans assign one of 5 narrowing-only kernel-enforced syscall profiles (exposed via `/proc/agents/<id>/caps` and `agentpanel`):
1. **`standard`** (default): All implemented Linux syscalls permitted subject to capability checks; blocks dangerous/privileged syscalls (`reboot`, `MYOS_PRIV` host-only controls, unsupported `clone` namespace flags, raw `AF_INET` without `CAP_NET_RAW_INET`).
2. **`readonly-research`**: Permits filesystem reads and runtime essentials while blocking filesystem mutations (`write` to regular files, `mkdir`/`unlink`/`rename`/`chmod`/`truncate`/`ftruncate`), execution, and network socket creation (`-EPERM` + `AUDIT_EVENT_DENIED`).
3. **`no-network`**: Denies `AF_INET`/`AF_INET6` sockets and outbound network calls while preserving `AF_UNIX` IPC (`socket(AF_UNIX, ...)`) for local daemon communication.
4. **`no-exec`**: Blocks `execve` and `PROT_EXEC` memory mappings after spawn.
5. **`strict`**: Restricts the agent to a minimal runtime subset (`read`/`write`/`close`/`exit`/`brk`/`mmap`/`mprotect`/`futex`/time); any disallowed syscall logs `AUDIT_EVENT_DENIED` and immediately terminates the violating process via `SIGKILL`.
- **Monotonic Narrowing**: Child agent delegation enforces `agent_sc_profile_is_subset(child, parent)` so a sandboxed child can never widen its parent's syscall profile (`scallow_test.elf` 12/12 + per-profile `sysfuzz` verified).

---

## 9. Bounded `uninterruptible_wait` & Lock Ordering

- `uninterruptible_wait` is restricted strictly to `kmutex_lock` contention and `scheduler_wait_until` short kernel condition waits (`unint_test.elf` + `/proc/kmutex`).
- **Hold-Time Accounting**: Every `kmutex_t` tracks acquisition count, contentions, max hold time (ms), and threshold warnings (`kmutex_begin_long_op`/`kmutex_end_long_op` annotates intentional long disk formatting/sync ops); full regression runs complete with **0 hold-time warnings**.
- **Termination & Freeze Safety**: Contended processes blocked in `kmutex_lock` or `scheduler_wait_until` still terminate cleanly on `SIGKILL`, `agent_kill`, and sibling `exit_group`, and freeze/resume cleanly under emergency killswitch and CPU budget suspension without deadlocking host FAT16/bcache I/O (`unint_test.elf` 6/6).

---

## 10. Kernel Race-Hunting Mode (`MYOS_STRESS=1`)

- **Instrumentation**: Optional compile-time `MYOS_STRESS=1` flag (`src/stress.c`, off in default builds) injects PRNG-seeded preemptions at syscall entry/exit, mutex unlock, and wait/wake boundaries, randomizes PIT timeslices, asserts `MIGHT_SLEEP()` is never called in ISR or IRQ-disabled critical sections, tracks `kmutex` lock acquisition order pairs (`lockdep`-lite), and detects spurious sleeps with condition already true (`slept_cond_true`).
- **20-Seed Campaign Results (`tools/run_stress_seeds.sh`)**: **20/20 seeds (`1001..1020`) PASSED** across Sessions 3, 10B, 16–21, 24, 25 and 2,000-iter `sysfuzz`, with **`lockdep_inversions: 0`** and **`slept_cond_true: 0`** on every seed.
- **Nightly Fresh-Seed Runs & One-Command Local Reproducer**: Nightly CI generates fresh cryptographic random seeds each run via `--random` (`./tools/run_stress_seeds.sh 5 stresslogs/nightly_stress.log --random`) and logs both `seeds_used.txt` and `sysfuzz_seed.txt` inside the `nightly-stress-seeds-and-logs` workflow artifact. Any failing seed can be reproduced locally in one command:
  ```bash
  ./tools/run_stress_seeds.sh --repro <SEED>
  ```
- **Races Uncovered & Fixed**: Pipe close/free UAF (`src/pipe.c`), `tmpfs` refcount race (`src/tmpfs.c`), COW/demand-page/PMM frame refcount races + `SYS_TEST_HARDENING` validation (`src/pmm.c`, `src/vmm.c`, `src/paging.c`), atomic `PROC_EMBRYO` process slot allocation (`src/process.c`), `futex` bucket/bad-timeout handling (`src/futex.c`), non-reentrant static `agent_create` caps buffer & `fd_get_ref` `ioctl` (`src/syscall.c`), TCP `tcp_send`/`tcp_recv`/`tcp_rx` lost wakeups & ring-count IRQ race (`src/net/tcp.c`), `KILLED` agent resumption guard (`src/agent.c`), and IRQ-safe `serial_printf`/`ksnprintf` (`src/serial.c`).

---

## v0.10.0 Security Additions
- **`CAP_PKG_INSTALL` (`1 << 17`)**: Kernel-enforced gate on `/var/lib/mpkg` and `/etc/mpkg` writes in `agent_check_access()` (`src/agent.c`), verified by escape-matrix row `pkg_install without cap` and mutant `PKG_INSTALL` in `tools/mutation_check.sh` (24/24 mutants killed).
- **Ed25519 Signed Packages (`mpkg`) & OpenSSL 3.4.0 CA Bundle**: `mpkg` verifies Ed25519 signatures on both `INDEX.tsv` and every `.tar.gz` archive against `/etc/mpkg/keys/repo.pub` and enforces declarative-only manifests (no install scripts). `ssltest` verifies `/etc/ssl/certs/ca-bundle.crt` (112 root CAs), fail-closed RTC validity, and expired certificate rejection.
- **Real `max_mem_pages` Enforcement**: `SYS_MMAP`/`SYS_MUNMAP`/`SYS_BRK` enforce `agent_check_mem` returning `-ENOMEM` + `AUDIT_EVENT_BUDGET_EXCEEDED` (verified by `ADV-9` memory bomb and `ADV-10` output flood in the 10-case Code Interpreter demo).
- **Immutable Releases**: `.github/workflows/release.yml` refuses to overwrite existing `v*` release tags and embeds `SHA256SUMS` directly in release notes.




## R1 information-flow control (development)

The kernel now records monotone 32-bit thread-group labels, propagates them through pipes, AF_UNIX streams and tmpfs I/O, and checks tainted agent requests at direct AF_INET socket entry points. Filesystem persistence, shared writable memory, delegated Intent Bus sinks and declassification are pending. See [current rules and limitations](flow_control.md).
