# Information-flow control (R1 development)

This document describes the developing kernel label, persistent file-label store, and direct network and executable-mapping gates. R1 is still in development. The covered channels and limitations below define the current security boundary.

## Label model and rules

A label set is a 32-bit unsigned mask. Bit assignments are shared by kernel and userland via `libmyos/include/flow.h`.

| Bit | Label | Intended source |
| --- | --- | --- |
| 0 | `UNTRUSTED_NET` | External network data |
| 1 | `UNTRUSTED_FILE` | Untrusted file or package data |
| 2 | `UNTRUSTED_USER_APP` | Untrusted application content |
| 3 | `SECRET` | Secret material |
| 4 | `PII` | Personally identifying data |
| 5 | `MODEL_OUTPUT` | Model-generated data |

The remaining 26 bits can be assigned in `/etc/flow.d/tags.conf` when the administrator compiles the policy. The kernel operates on masks. The six built-in bit assignments are fixed.

Let `T(p)` be the taint of process thread group `p`, and `L(o)` be the label mask of an object `o`. Labels form a join-semilattice under set inclusion with union as the join. The implemented transitions are monotone:

- Successful pipe and AF_UNIX stream writes join `T(p)` into the channel's label set before publishing bytes. Reads join the channel labels into `T(p)` before returning data.
- A tmpfs write joins the writer's labels into the node under the filesystem lock. Reads join the node labels into the reader. The label lives on the inode-like `tmpfs_node_t`, so reopening or linking the same node preserves it.
- FAT file creation, writes, truncation and rename preserve or join labels before publishing changes. FAT reads join stored labels into the reader. A successful file mapping joins the backing vnode's labels into the mapping process.
- External IPv4 ingress joins `UNTRUSTED_NET` into incoming packet labels. Local loopback preserves the sending process's labels through internal packet metadata. Accepted TCP/UDP payloads join into the receiving socket's labels. Receiving bytes joins those labels into the receiving thread group. The interface identity determines external ingress, avoiding false taint for local Go HTTP servers.
- A newly allocated thread group starts with its parent's labels when spawned, forked, or cloned. Threads in the same group share one atomic label set, and `execve` preserves that group.
- The self-labeling syscall joins the supplied mask into the caller's labels. No label-removal syscall exists.

Pipe and socket labels are sticky for the object's lifetime, including after buffers are drained. A writer to a channel containing previously tainted data is not automatically tainted unless it reads the channel. Labels are deliberately coarse at process and stream granularity.

FAT labels are stored in `/var/lib/flow/labels.db` as an append-only set of checksummed 512-byte records. The backend keys are device and FAT directory-entry slot. Renames join the source label into the destination slot. Slot reuse can inherit old labels, which preserves monotonicity at the cost of false positives. The preallocated store holds 2,048 updates. Replay rejects a torn or corrupt record and prevents subsequent unrecorded label additions. Capacity exhaustion also rejects an update. This is a conservative bounded store; reclaiming labels safely and replacing the backend with native inode extended attributes remain future work.

## Kernel interface and policy

`flow_query(fd, &labels)` (`SYS_FLOW_QUERY`, 1019) returns the calling thread group's labels for `fd == -1`. An open pipe endpoint, socket, tmpfs vnode, or FAT vnode can be queried through a current file descriptor. Other object types return `EOPNOTSUPP`. Invalid descriptors return `EBADF` and invalid output addresses return `EFAULT`.

`flow_add(labels)` (`SYS_FLOW_ADD`, 1022) adds labels to the current thread group, including all existing threads. Both calls are listed in the central syscall policy table and all existing allowlist profiles. `FlowTaint` in `/proc/agents/<id>/status` is the decimal union of live thread groups currently associated with that agent.

The host compiler (`python3 tools/flow_compile.py userland/data/flow.d compiled.bin`) combines the tags, source roots and `*.policy` rules into a bounded binary configuration loaded at boot. The shipped source roots are `/etc/net-secrets.d` and `/home/untrusted`. Rules match any listed label, and the most restrictive applicable class or syscall rule wins. Invalid configurations activate the kernel's conservative fallback rules. Skill selectors and declassification masks can be compiled, but skill enforcement and declassification are pending.

For an agent with `CAP_NET_RAW_INET`, AF_INET `connect`, `send`, and `sendto` evaluate its current labels. With the shipped policy, any of `UNTRUSTED_NET`, `UNTRUSTED_FILE`, `UNTRUSTED_USER_APP`, or `SECRET` causes `EACCES` at the socket entry point. `write` and `writev` on an AF_INET socket reach the same send path. The `exec` class is checked for `execve`, executable `mmap`, and `mprotect` adding execute permission. The executable and its interpreter headers contribute file labels to the `execve` decision. A rule requiring approval currently blocks the request with `EACCES`. Nonzero permitted masks and blocked decisions use the existing hash-chained audit ring with the operation and hexadecimal label mask. Existing capability checks and killswitches still apply.

## Threat model and limitations

This kernel increment provides provenance tracking through the listed object transfers and a direct network boundary for tainted agent processes. It assumes the existing trusted kernel and agent-capability isolation. The raw network gate applies to agent-bound processes. A trusted, unconfined proxy can currently act on behalf of agents, so the full R1 consequence-prevention property requires intent-bus and provider enforcement.

The following work remains:

- Package, memory, model and UI source labels. The FAT store has bounded capacity, conservative slot reuse, and lacks stable native inodes and path fallback. Full filesystem crash-recovery guarantees remain pending.
- Shared writable mappings, anonymous shared memory, futex synchronization, eventfd/timerfd/epoll, signal payloads, process exit status and wait, and other IPC channels. A tmpfs `MAP_SHARED` mapping currently receives labels at map time only. A later writer through shared memory can influence an already-mapped process without a kernel read.
- Implicit control flow, file existence/size, EOF, readiness, signals, scheduler timing, and resource exhaustion are potential covert channels. These require conservative tracking where feasible and explicit bounds where they cannot be eliminated.
- A concurrent change to a thread group's taint after a network syscall enters can occur during a blocking backend operation. Enforcing the final transmission boundary remains necessary for a multithreaded attacker.
- The intent bus currently travels over AF_UNIX streams. A trusted broker that receives tainted bytes can accumulate sticky process taint and propagate it to unrelated clients. Message-level labels and handles are required to avoid this loss of precision and to enforce delegated tool calls. Long-lived processes do not currently have a trusted reset mechanism.
- Sensitive file mutation outside private scratch areas, memory/window/package and delegated skill gates, human approvals with source provenance, typed declassification, and planner and quarantined agent roles.

## Reproducing the current tests

Build the guest and run the isolated flow regression session:

```sh
make -j$(nproc)
bash tools/build_disk.sh
bash tools/test_flow.sh
bash tools/test_flow_policy.sh
python3 tools/syscall_policy_audit.py
bash tools/test_flow_mutants.sh
```

The flow test covers pipe and AF_UNIX propagation across a process boundary, tmpfs and FAT reads and mappings, FAT write and rename, monotonic fork/exec inheritance, clean and labeled UDP loopback, direct network denial after self-labeling an agent with `SECRET`, and execution gate denials. It checks the kernel audit entries and recomputes the SHA-256 chain from the serial transcript, then reboots the guest to verify persistent labels. The policy test covers custom tags and class and syscall policies, and the host store test covers replay, torn records, and exhaustion. The full boot suite includes these as session 30. The mutation harness verifies each selected disabled check against its own expected regression row.

Full R1 completion requires additional propagation, laundering, approval, role, overhead, demo, and benchmark tests from the phase plan. No full-phase performance or attack-success figures have been established.

The initial R1 focused guest run passed seven checks and verified 54 chained records. Its nine IFC mutants each failed their expected row and left the six other rows passing. The initial full mutation suite detected all 24 existing syscall policy mutants, nine memory-accounting mutants, and nine IFC mutants. Evidence is available in [test output](evals/r1-flow-tests.txt), [guest serial transcript](evals/r1-flow-serial.txt), [IFC mutation output](evals/r1-flow-mutants.txt), [complete mutation output](evals/r1-full-mutation.txt), and [syscall policy audit](evals/r1-flow-policy-audit.txt). These results cover the initial kernel implementation only.

The expanded focused guest run passed all 13 rows and verified 69 chained audit records. The [guest serial transcript](evals/r1-persistent-exec-serial.txt) includes the direct execution denials, and the [same-disk reboot transcript](evals/r1-persistent-reboot-serial.txt) confirms the persisted label. The [host store tests](evals/r1-current-store-test.txt) passed replay, torn-record rejection and exhaustion. Custom policy tests passed for a newly defined tag in a [permitted guest](evals/r1-custom-policy-allow-serial.txt), a [denied guest](evals/r1-custom-policy-deny-serial.txt), and a [syscall-specific denial](evals/r1-custom-policy-syscall-serial.txt). The [updated syscall policy audit](evals/r1-current-policy-audit.txt) verified all 199 entries. The [expanded mutation run](evals/r1-current-mutation.txt) detected 24 security-policy, nine memory and 14 IFC mutants. Every IFC mutant failed its designated row with 12 other rows passing.

## Regression verification

For the initial R1 kernel revision, with the required cached guest tools installed and a fresh disk image, three consecutive full-suite runs passed all 27 session units with `MYOS_SKIP_DISK_BUILD=1 MYOS_JOBS=2`: [run 1 (177 seconds)](evals/r1-full-suite-1.txt), [run 2 (168 seconds)](evals/r1-full-suite-2.txt), and [run 3 (172 seconds)](evals/r1-full-suite-3.txt). These include existing Sessions 1-29 and the new Session 30. The [canary suite](evals/r1-full-canary.txt) also detected all six deliberate bugs on that revision. The earlier validation exposed missing BusyBox-related artifacts and a false external-taint classification on local loopback that broke the Go agent in Session 26. The loopback fix and the fresh disk eliminated those reproducible failures. A later attempt using four parallel workers also missed a Lua pipeline output, which prompted the lower-concurrency sequence and improved failure logging.

After the persistent storage and executable gate changes, a fresh disk build preceded a [canary run](evals/r1-current-canary.txt) that caught all six deliberate defects. Three consecutive complete regression runs with the same two-worker configuration passed all 27 session units in [188 seconds](evals/r1-current-suite-1.txt), [185 seconds](evals/r1-current-suite-2.txt), and [175 seconds](evals/r1-current-suite-3.txt). The Session 30 result includes both flow-control tests and the custom-policy tests. These results establish regression coverage for the current kernel increment; the remaining R1 requirements are listed above.

GitHub's [first feature-branch CI run](https://github.com/PraneetNS/MyOS/actions/runs/50660533546) passed the smoke build and failed full regression sessions 25 and 27 under four software-emulated guests. Session 25 observed a FAT mutex hold warning during the durable boot-time label update. Session 27 timed out during the 5,000-entry directory test, also observed on [the preceding main revision](https://github.com/PraneetNS/MyOS/actions/runs/50760542007). The follow-up classifies synchronous label persistence and replay as long disk operations and selects two CI regression workers. Local [targeted regression sessions 25, 27 and 30](evals/r1-ci-recovery-local.txt) all passed after the changes.

## Microbenchmark

Run `bash tools/measure_flow.sh /path/to/baseline/myos.iso` with the current kernel and disk built. It copies the same disk into separate guests and runs the identical benchmark binary for five samples of 20,000 iterations per operation. It measures virtual TSC cycles per getpid, per pipe or Unix-socket write/read pair, and per tmpfs seek/write/seek/read group. The IFC guest is measured with a clear label mask and with PII taint.

The first run was conducted while other QEMU tests were active. Even getpid, whose handler has no IFC hook, varied by 16.43% across the guests. As a result, the [first-run raw samples](evals/r1-flow-overhead-initial.txt) are a noisy trial and do not establish IFC overhead. A repeat pinned both guest configurations to host CPU 15 with `taskset -c 15`. The median of five samples was:

| Operation | Pre-IFC cycles | IFC clean cycles | Change | IFC PII-tainted cycles |
| --- | ---: | ---: | ---: | ---: |
| getpid | 1249.23 | 1381.76 | +10.61% | 1469.97 |
| Pipe roundtrip | 4347.10 | 4392.23 | +1.04% | 4344.40 |
| Unix socket roundtrip | 3909.81 | 4223.40 | +8.02% | 4316.28 |
| tmpfs roundtrip | 6224.74 | 5840.57 | -6.17% | 5760.21 |

The [pinned raw samples](evals/r1-flow-overhead-pinned.txt) were collected during other tests and retained for comparison. A final CPU-pinned run after all regression, canary and mutation guests had finished produced the following median cycles per operation.

| Operation | Pre-IFC cycles | IFC clean cycles | Change | IFC PII-tainted cycles |
| --- | ---: | ---: | ---: | ---: |
| getpid | 1156.09 | 1324.37 | +14.56% | 1375.13 |
| Pipe roundtrip | 3536.01 | 4063.78 | +14.93% | 4044.13 |
| Unix socket roundtrip | 3679.44 | 4146.40 | +12.69% | 4139.36 |
| tmpfs roundtrip | 4906.97 | 5552.65 | +13.16% | 5824.93 |

The [final raw samples](evals/r1-flow-overhead-quiet.txt) show a similar shift even for getpid. These are observed guest-cycle measurements. The IFC-specific overhead and the 5% whole-workload target remain unestablished, and the full upstream BusyBox suite comparison remains pending.
