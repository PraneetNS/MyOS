# Information-flow control (R1 development)

This document describes the initial kernel label and direct-network enforcement implementation. R1 is still in development. The covered channels and limitations below define the current security boundary.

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

The remaining 26 bits are available for future labels. Runtime tag-name configuration is pending.

Let `T(p)` be the taint of process thread group `p`, and `L(o)` be the label mask of an object `o`. Labels form a join-semilattice under set inclusion with union as the join. The implemented transitions are monotone:

- Successful pipe and AF_UNIX stream writes join `T(p)` into the channel's label set before publishing bytes. Reads join the channel labels into `T(p)` before returning data.
- A tmpfs write joins the writer's labels into the node under the filesystem lock. Reads join the node labels into the reader. The label lives on the inode-like `tmpfs_node_t`, so reopening or linking the same node preserves it.
- Mapping a labeled tmpfs file joins the node labels into the mapping process when `mmap` succeeds.
- External IPv4 ingress joins `UNTRUSTED_NET` into incoming packet labels. Local loopback preserves the sending process's labels through internal packet metadata. Accepted TCP/UDP payloads join into the receiving socket's labels; receiving bytes joins those labels into the receiving thread group. The interface identity determines external ingress, avoiding false taint for local Go HTTP servers.
- A newly allocated thread group starts with its parent's labels when spawned, forked, or cloned. Threads in the same group share one atomic label set, and `execve` preserves that group.
- The self-labeling syscall joins the supplied mask into the caller's labels. No label-removal syscall exists.

Pipe and socket labels are sticky for the object's lifetime, including after buffers are drained. A writer to a channel containing previously tainted data is not automatically tainted unless it reads the channel. Labels are deliberately coarse at process and stream granularity.

## Kernel interface and policy

`flow_query(fd, &labels)` (`SYS_FLOW_QUERY`, 1019) returns the calling thread group's labels for `fd == -1`. An open pipe endpoint, socket, or tmpfs vnode can be queried through a current file descriptor. Other object types return `EOPNOTSUPP`. Invalid descriptors return `EBADF` and invalid output addresses return `EFAULT`.

`flow_add(labels)` (`SYS_FLOW_ADD`, 1022) adds labels to the current thread group, including all existing threads. Both calls are listed in the central syscall policy table and all existing allowlist profiles. `FlowTaint` in `/proc/agents/<id>/status` is the decimal union of live thread groups currently associated with that agent.

For an agent with `CAP_NET_RAW_INET`, AF_INET `connect`, `send`, and `sendto` also evaluate its current labels. Any of `UNTRUSTED_NET`, `UNTRUSTED_FILE`, `UNTRUSTED_USER_APP`, or `SECRET` causes `EACCES` at the socket entry point. `write` and `writev` on an AF_INET socket reach the same send path. A nonzero permitted mask and every denial use the existing hash-chained audit ring with the operation and hexadecimal label mask. Existing capability checks and killswitches still apply. This is a fixed direct-network rule. Configurable policy loading, destination-specific declassification, and approval are pending.

## Threat model and limitations

This kernel increment provides provenance tracking through the listed object transfers and a direct network boundary for tainted agent processes. It assumes the existing trusted kernel and agent-capability isolation. The raw network gate applies to agent-bound processes. A trusted, unconfined proxy can currently act on behalf of agents, so the full R1 consequence-prevention property requires intent-bus and provider enforcement.

The following work remains:

- Automatic file, package, memory, model, and UI source labels, with a crash-safe persistent file-label database and canonical identity handling. Persistent regular files currently have no stored flow labels.
- Shared writable mappings, anonymous shared memory, futex synchronization, eventfd/timerfd/epoll, signal payloads, process exit status and wait, and other IPC channels. A tmpfs `MAP_SHARED` mapping currently receives labels at map time only. A later writer through shared memory can influence an already-mapped process without a kernel read.
- Implicit control flow, file existence/size, EOF, readiness, signals, scheduler timing, and resource exhaustion are potential covert channels. These require conservative tracking where feasible and explicit bounds where they cannot be eliminated.
- A concurrent change to a thread group's taint after a network syscall enters can occur during a blocking backend operation. Enforcing the final transmission boundary remains necessary for a multithreaded attacker.
- The intent bus currently travels over AF_UNIX streams. A trusted broker that receives tainted bytes can accumulate sticky process taint and propagate it to unrelated clients. Message-level labels and handles are required to avoid this loss of precision and to enforce delegated tool calls. Long-lived processes do not currently have a trusted reset mechanism.
- Declarative policy compilation, sensitive file mutation/exec/memory/window/package gates, human approvals with source provenance, typed declassification, and planner and quarantined agent roles.

## Reproducing the current tests

Build the guest and run the isolated flow regression session:

```sh
make -j$(nproc)
bash tools/build_disk.sh
bash tools/test_flow.sh
python3 tools/syscall_policy_audit.py
bash tools/test_flow_mutants.sh
```

The flow test covers pipe and AF_UNIX propagation across a process boundary, tmpfs reopen with ordinary read and private mmap, monotonic fork/exec inheritance, clean and labeled UDP loopback, and direct network denial after self-labeling an agent with `SECRET`. It checks the kernel audit entries and recomputes the SHA-256 chain from the serial transcript. The full boot suite includes this as session 30. The mutation harness verifies each selected disabled check against its own expected regression row.

Full R1 completion requires the additional propagation, laundering, approval, role, persistence, overhead, demo, and benchmark tests from the phase plan. No R1 performance or attack-success figures have been established.

The current focused guest run passed all seven checks and verified 54 chained records. The initial eight IFC mutants each failed their expected row and left the five other rows passing. The new loopback provenance row is included in the updated mutation harness. Evidence from the initial run (terminal line endings and trailing whitespace normalized for Git) is available in [test output](evals/r1-flow-tests.txt), [guest serial transcript](evals/r1-flow-serial.txt), [mutation output](evals/r1-flow-mutants.txt), and [syscall policy audit](evals/r1-flow-policy-audit.txt). These results cover the initial kernel implementation only.

## Microbenchmark

Run `bash tools/measure_flow.sh /path/to/baseline/myos.iso` with the current kernel and disk built. It copies the same disk into separate guests and runs the identical benchmark binary for five samples of 20,000 iterations per operation. It measures virtual TSC cycles per getpid, per pipe or Unix-socket write/read pair, and per tmpfs seek/write/seek/read group. The IFC guest is measured with a clear label mask and with PII taint.

The first run was conducted while other QEMU tests were active. Even getpid, whose handler has no IFC hook, varied by 16.43% across the guests. As a result, the [first-run raw samples](evals/r1-flow-overhead-initial.txt) are a noisy trial and do not establish IFC overhead. A quieter run and the full upstream BusyBox suite comparison are still needed to assess the 5% target.
