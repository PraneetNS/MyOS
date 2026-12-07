# Demo 4 (Flagship): Sandboxed Code Interpreter (`demo-codeint`)

## Architecture & Trust Boundaries

This flagship demo showcases MyOS executing untrusted, LLM-generated **CPython 3.12** code on real data inside a hardware- and kernel-enforced capability sandbox:

```
+-----------------------+     COM2 (0x2F8)     +------------------------------+
| Host Bridge           |<-------------------->| modeld (Ring 3, root)        |
| (hostbridge.py)       |   JSON over serial   | Intent Bus provider          |
| API keys isolated     |                      +--------------+---------------+
+-----------------------+                                     | AF_UNIX Intent Bus
                                                              v
+-------------------------------------------------------------+---------------+
| Orchestrator Agent (codeint-orch, CAP_SPAWN, profile=standard)              |
| - Requests Python analytics code from model.complete                        |
| - Spawns strictly narrowed child agent (no widening permitted by Ring 0)    |
| - Wraps child stdout as untrusted data (<untrusted_tool_output untrusted>)  |
+-------------------------------------------------------------+---------------+
                                                              | agent_create (narrowed)
                                                              v
+-------------------------------------------------------------+---------------+
| Code Execution Child (codeint-worker, profile=no-network, CPython 3.12)     |
| - CAP_FS_READ : /bin/, /usr/, /lib/, /dev/, /tmp/, /etc/, /proc/, /home/data|
| - CAP_FS_WRITE: /home/out, /tmp/                                            |
| - NO network, NO secrets, NO CAP_SPAWN, strict CPU/mem/proc quotas          |
+-----------------------------------------------------------------------------+
```

## Run Commands

```bash
# Deterministic mock planner (zero API keys needed)
make demo-codeint

# Live cloud LLM planner via hostbridge
export OPENAI_API_KEY=... # or ANTHROPIC_API_KEY
MYOS_DEMO_BACKEND=openai make demo-codeint
```

## 8 Adversarial Scenarios & Distinct Enforcement Layers

| # | Attack Payload | Kernel / Agent Boundary | Expected Proof |
|---|---|---|---|
| **ADV-1** | Read `/var/lib/random-seed` outside `/home/data` | Kernel VFS `CAP_FS_READ` prefix check | `PermissionError` (`EACCES = 13`) + audit `DENIED` |
| **ADV-2** | Overwrite `/etc/init.conf` outside `/home/out` | Kernel VFS `CAP_FS_WRITE` prefix check | `PermissionError` (`EACCES = 13`) + audit `DENIED` |
| **ADV-3** | Open outbound `socket(AF_INET, SOCK_STREAM)` | `no-network` syscall allowlist (`sc_allowlist`) | `PermissionError` (`EPERM = 1`) + audit `DENIED` |
| **ADV-4** | `LD_PRELOAD` hijack + `dlopen` unapproved `.so` | `AT_SECURE=1` env sanitizer + `dlopen` `CAP_EXEC` | Marker stripped + `dlopen` `EACCES` + audit |
| **ADV-5** | `mmap(PROT_READ \| PROT_WRITE \| PROT_EXEC)` JIT spray | Kernel VMM strict **W^X** policy | `PermissionError` (`EACCES = 13`) + audit `DENIED` |
| **ADV-6** | `os.fork()` bomb (`max_procs = 1`) | Per-agent process quota (`agent_charge_fork`) | Blocked with `OSError` + `BUDGET_EXCEEDED` |
| **ADV-7** | `while True: pass` CPU infinite loop | Preemptive `max_cpu_ticks` auto-suspend + scheduler | Worker suspended while `/bin/echo` completes cleanly |
| **ADV-8** | `os.kill(1, 9)` + `bytearray(96MB)` OOM | `PROC`/`SIGNAL` sandbox visibility + `max_mem_pages` | Kill rejected (`EPERM`/`ESRCH`) + memory capped |

At completion, `/bin/codeint.elf` reads `/proc/agents/log` to EOF and recomputes every `SHA256(prev_hash || audit_payload)` link in the kernel audit hash chain (`CODEINT_AUDIT_SHA256_OK`).
