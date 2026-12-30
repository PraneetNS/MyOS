# Demos

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

| Demo | Shows | Runs by itself |
|:---|:---|:---|
| [Code interpreter](../demo/code-interpreter/README.md), `make demo-codeint` | Python code from a model in a sandbox, ten attacks that are stopped, and a check of the audit log's hash chain | Yes |
| [Organizer](../demo/organizer/README.md) | Deleting a file needs your approval, and an agent cannot approve itself | Type the commands |
| [Researcher](../demo/researcher/README.md) | What an agent remembers stays marked as untrusted | Type the commands |
| [Red team](../demo/red-team/README.md) | Attacks stopped by the kernel and by the network gateway | Type the commands |

None of them needs a model or an API key: `demo-codeint` uses a scripted one. It does need the CPython add-on.

`make demo-organizer`, `make demo-researcher` and `make demo-redteam` only start MyOS and save its log and screenshots in `demo_recordings/`. They do not run the commands.

What protects you, and what does not, is in the [security model](security_model.md).
