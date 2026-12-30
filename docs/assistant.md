# The Assistant: `ask`

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

`ask` lets a person use MyOS in plain language. Setup is in the [README](../README.md).

```
ask what is using the most memory?      one question
ask                                     a conversation; leave with exit or Ctrl-D
```

On the desktop, the Assistant app shows the same agent in a chat window, and approvals appear in the window manager's own dialog.

| Option | Effect |
|:---|:---|
| `--read <dir>` | Also allow reading here (up to 4 times) |
| `--write <dir>` | Also allow writing here (up to 4 times) |
| `--tokens <n>` | Token budget for the session, enforced by the kernel. Default 200000 |
| `--no-memory` | Do not use saved memories |

## How a request runs

```
you -> ask (unconfined, owns the terminal)
         -> agentrun (confined kernel agent)
              -> intentd -> modeld -> COM2 -> host bridge -> model
              -> intentd -> skilld -> child attached to the agent -> kernel check -> file
```

1. `ask` checks `model.status` and explains what to do when no model is connected.
2. It starts `agentrun` as a kernel agent. The agent reads `/home`, `/proc`, `/share` and `/tmp`, writes `/home/out`, and calls `fs.`, `sys.`, `mem.`, `app.`, `agent.` and `model.` skills. `/etc` is left out because it can hold secrets that a cloud model has no need to see.
3. The model gets only the skills this agent may call, with their schemas.
4. A sensitive call such as `fs.delete` stops at the bus. `ask` shows the call with its arguments and waits for `y`. No answer within 30 seconds means no.
5. The full trace is in `/home/out/agent-<id>.log`. Every call is in the audit log.

## What protects you

- **The kernel decides.** A model that is tricked by text in a file still cannot leave its directories.
- **Agents cannot approve.** `intentd` refuses approval messages from any agent process.
- **Clean terminal.** Control characters in model or tool text are removed before printing.

Files the assistant reads are sent to the model you connected. Inside its write directories it can overwrite files without asking. `undoctl undo last`, or the **Undo changes** button in the Assistant window, takes that back. See [the agentic layer](agentic.md), also for helpers and standing agents.

## Limits

- The local `llama` backend can chat but cannot use tools.
- `ask` has no network skill. Use `agentrun` with explicit capabilities for that.

## Tests

`python3 tools/test_ai_loop.py` boots two VMs and runs `ask` against `tools/fake_claude.py`, a stand-in that enforces the Claude API's request rules. It needs no key. It does not show how well a real model performs. This is session 31 of `tools/test_boot.sh`.
