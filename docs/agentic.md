# The agentic layer

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

Undo, teams of agents, agents that work on a schedule, and fair access to the model. It builds on [kernel agents](agents.md), the [intent bus](intent_bus.md), the [model daemon](model_daemon.md) and the [assistant](assistant.md).

## What you can do

### Take back what an agent did

Press **Undo changes** in the Assistant window, or use the command:

```
undoctl list                     every recorded change (add an agent id for one agent)
undoctl undo last                undo everything the last agent and its helpers changed
undoctl undo 7                   the same for agent 7
undoctl undo last --force        also where the file has changed since
undoctl clear                    forget all records and free the space
```

A file that has changed since is left alone and named. With `--force` the newer version is recorded first, as `undo --force` in the list. Agents can read their own team's changes with the skill `fs.history`. The skill `fs.move` moves or renames one file and never replaces another.

### Let an agent use helpers

The assistant can split a job. It has these skills, and so does `agentrun --helpers`:

| Skill | Effect |
|:---|:---|
| `agent.spawn` | Start a helper with a `goal`. Optional: `name`, `read` and `write` folders, `tokens`, `helpers` (it may start its own) |
| `agent.wait` | Wait up to 35 s for a helper and get its result |
| `agent.result` | State or result without waiting |

By default a helper reads what its parent reads, writes nothing, and gets a quarter of the parent's tokens, at most 50,000. A helper's result reaches the parent marked as untrusted data, like any tool result.

### Agents that work by themselves

Describe one in `/home/agents/<name>.agent`:

```
goal=Sort new files in /home/inbox into folders by type
on=/home/inbox
read=/home/inbox
write=/home/inbox
tokens=20000
```

Give exactly one of `every=30m` (10s to 31d), `at=08:00` (local time) and `on=<file or folder>`. `read` and `write` take up to 8 folders, separated by commas. `tokens` is the budget per day. An unknown key is an error.

It needs your approval once, in the Agents app (switch **Standing**) or with the command:

```
agentd list
agentd approve tidy      shows the goal, folders and budget, then asks
agentd run tidy          run it now
agentd log tidy          its last answer
agentd deny tidy         withdraw the approval and stop it
```

Any change to the file withdraws the approval and stops a run in progress.

### See how busy the model is

`intentctl call model.status` reports `queue_depth`, `waiting` per class, `in_flight` and `max_in_flight`.

## What is guaranteed, and by what

| Guarantee | Enforced by |
|:---|:---|
| No agent can read or change the undo store or the approvals, or change `/etc/myos`, whatever folders it was given. Moving a parent folder away is refused too | Kernel, `path_guarded()` in `src/agent.c` |
| A helper has no right that its parent lacks | Kernel, `agent_create`. `agentd` makes that call from a process attached to the parent |
| Tokens and network bytes a helper uses also count against every agent above it. Its other limits are no higher than its parent's | Kernel |
| At most 4 running helpers per agent, and 3 levels including the top one | Kernel |
| Helpers end when the agent above them is ended | Kernel. When it exits without being ended, `agentd` ends them within about 2 s |
| Undoing reaches no further than the agent's own write folders, even if a folder was swapped for a link | Kernel: the file work of an undo runs in a temporary agent with those folders |
| Only you can undo, clear records, or approve, run and stop standing agents | The bus passes on the kernel's identity of the caller, and the daemons refuse every agent |
| A program that clicks in the Agents app cannot approve | Approving there opens the window manager's own dialog |
| Of several requests for approval, the one on screen is never replaced, and a new one accepts no Allow for 0.4 s | `wm` |
| An agent cannot make itself more urgent at the model | The class follows from how the kernel says it was started |

### Undo in detail

`skilld` records a change before it happens, on disk, and completes the record afterwards from what is really there. If the old content cannot be saved, the change is refused. Two exceptions apply to `fs.delete` and `fs.move`: a deleted file over 4 MB is not kept (you approved that delete), and a move compares only the first 4 MB.

### The order at the model

Up to 4 requests are outstanding at the host bridge, at most 2 per team, and one of the 4 places is kept for interactive use. Waiting requests are served by class: the assistant and your own commands, then other agents and helpers, then standing agents. Within a class the team, then the agent, that was served longest ago goes first. After 20 s of waiting any request counts as urgent. An agent may have 4 requests in the queue and a team 8. Local models run in their own process, one request at a time.

## Limits

- **Only changes made through the `fs.` skills are recorded.** A program that an agent runs itself (it needs the right to execute) writes files directly, and that is not recorded. The assistant and standing agents have no such right.
- The store keeps 7 days, 1024 changes and 64 MB. One team gets 256 changes and 16 MB. After that its further changes are refused, so it cannot push out its own history. When the store is full, the oldest records of other teams that have ended make room.
- Files over 4 MB cannot be overwritten or appended to with `fs.write`. Folders are not moved or deleted.
- Anything done outside files, such as a message sent or an app opened, cannot be undone.
- Do not give an agent `--write /`. It cannot reach the guarded folders, but it could replace system programs, which run without limits after the next start.
- The approval dialog shows about two lines. The Agents app and `agentd approve` show everything.
- Standing agents: 16 files, 2 running at once, 10 minutes each. They have no network, memory or helpers, and calls that need approval are denied when nobody answers. Folder watching looks at names, sizes and times of up to 512 entries, not at subfolders' contents, every 2 s. Changes made during a run are missed if the agent may write to the watched folder.
- A helper also runs for at most 10 minutes. Its result is cut at 6000 bytes and dropped 10 minutes after it finished.
- If `agentd` stops, running helpers and standing agents are ended when it comes back. Token counts and approvals survive.
- One model answer can still exceed what is left of a budget, because the length of the prompt is only known afterwards.
- Pausing an agent does not pause its helpers. "Stop all agents" does.
- Tested with a scripted stand-in for the model. That shows that the boundaries hold and the parts work together, not how well a real model uses them.

## Tests

`python3 tools/hwtest_agentic.py [undo] [teams] [standing] [queue]` runs each part in its own VM, with attacks on each boundary. The desktop parts are in `tools/test_desktop.py`.
