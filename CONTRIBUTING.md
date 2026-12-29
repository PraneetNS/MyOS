# Contributing to MyOS

Thank you for helping. Bug reports, fixes, drivers, apps and documentation are all welcome. The [roadmap](docs/ROADMAP.md#-good-first-issues-for-new-contributors) lists good first issues.

## Principles

1. **Simple code.** Small, clear and readable is better than clever.
2. **Tested.** A change in behavior comes with an automated test.
3. **No regressions.** The normal build must keep starting with 64 MB of RAM (`-m 64`), and the small build with 1.25 MB.
4. **Honest claims.** Only describe a protection that the code enforces and a test checks. Write down the limits.

## Set up

Work on Linux, or WSL2 on Windows. Install the packages and the cross compiler as in [Build from source](README.md#build-from-source), then:

```bash
make all                  # kernel and myos.iso
./tools/build_disk.sh     # programs and disk.img
make run                  # start it in this terminal
```

After a change in `src/`, run `make all`. After a change in `userland/` or `libmyos/`, run `./tools/build_disk.sh`, which builds the programs and a **new** `disk.img`: files you saved in the old one are lost.

Guides: [drivers and file systems](docs/drivers.md#write-your-own), [apps](docs/apps.md), [skills for agents](docs/intent_bus.md).

## Test

Run what fits your change. These need only the basic build, except that `hwtest_agentic`, `hwtest_fs`, `hwtest_lists` and `hwtest_unplug` also need `userland/busybox.elf`:

| Change | Command |
|:---|:---|
| Driver or file system | The matching `python3 tools/hwtest_*.py` |
| Assistant, skills | `python3 tools/test_ai_loop.py` |
| Model adapters | `python3 tools/test_model_adapters.py` |
| Desktop, apps | `make myos-desktop.iso && python3 tools/test_desktop.py` |
| New system call | `python3 tools/syscall_policy_audit.py` |

The full suite also needs the optional Linux programs described in the README:

```bash
./tools/test_boot.sh
MYOS_SESSIONS="16 17" ./tools/test_boot.sh    # only some sessions
```

If you cannot run all of it, say in the pull request what you ran.

## Send a pull request

1. Fork the repository and make a branch from `main`.
2. Keep it to one topic, with clear commit messages.
3. Say what it changes, why, and which tests you ran.

GitHub then builds it and runs a shorter set of tests. The full suite runs every night on `main`.

Report security problems as described in [SECURITY.md](SECURITY.md), not in a public issue.
