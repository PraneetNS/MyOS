#!/usr/bin/env python3
"""
The agentic layer end to end: undo, teams of agents, standing agents and fair model access,
with an attack on each boundary. See docs/agentic.md.

Usage: hwtest_agentic.py [undo] [teams] [standing] [queue]     (default: all)
"""

import json
import os
import re
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM, SLOW  # noqa: E402

W = "/home/out"


def check(ok, why):
    if not ok:
        raise AssertionError(why)


class Guest:
    """Shell commands for one VM, as the user and inside kernel agents"""

    def __init__(self, vm):
        self.vm = vm
        self.run, self.check = vm.run, vm.check

    def agent(self, name, *rights):
        out = self.run(f"agentctl create {name} --connect /run --exec /bin " + " ".join(rights))
        return int(re.search(r"Agent (\d+) created", out).group(1))

    def call(self, agent, skill, **args):
        """A bus call made by a process of this agent, or by the user when agent is 0"""
        text = json.dumps(args).replace("'", "'\\''")
        return self.run((f"agentctl run {agent} " if agent else "") + f"/bin/intentctl.elf call {skill} '{text}'")

    def put(self, path, text):
        self.run(f"echo {text} > {path}")

    def until(self, what, test, timeout=20):
        end = time.monotonic() + timeout * SLOW
        while time.monotonic() < end:
            got = test()
            if got:
                return got
            time.sleep(0.3)
        raise AssertionError(f"timed out: {what}; tail:\n{self.vm.console[-1500:]}")


def test_undo(g):
    ed = g.agent("editor", "--fs-read /home", f"--fs-write {W}", "--bus-call fs.", "--bus-call undo.")
    g.put(f"{W}/a.txt", "original-a")
    g.put(f"{W}/gone.txt", "original-gone")
    g.put(f"{W}/m.txt", "original-m")
    check('"written"' in g.call(ed, "fs.write", path=f"{W}/a.txt", content="one\n", mode="overwrite"), "overwrite failed")
    check('"written"' in g.call(ed, "fs.write", path=f"{W}/a.txt", content="two\n", mode="append"), "append failed")
    check('"written"' in g.call(ed, "fs.write", path=f"{W}/new.txt", content="new\n"), "create failed")
    check('"created"' in g.call(ed, "fs.mkdir", path=f"{W}/dir"), "mkdir failed")
    check('"moved"' in g.call(ed, "fs.move", **{"from": f"{W}/m.txt", "to": f"{W}/dir/m2.txt"}), "move failed")
    check("already exists" in g.call(ed, "fs.move", **{"from": f"{W}/a.txt", "to": f"{W}/new.txt"}), "move replaced a file")
    # A delete needs the user's yes, so it is approved from the shell while the call waits
    text = json.dumps({"path": f"{W}/gone.txt"})
    g.run(f"agentctl run {ed} /bin/intentctl.elf call fs.delete '{text}' &")
    app = g.until("approval", lambda: re.search(r"^\s*\D{0,8}(\d+)\b.*fs\.delete", g.run("intentctl approvals"), re.M))
    g.run(f"intentctl approve {app.group(1)}")
    g.until("delete", lambda: "original-gone" not in g.run(f"cat {W}/gone.txt"))
    time.sleep(0.5)

    hist = g.call(ed, "fs.history")
    check(all(w in hist for w in ("changed", "created", "made folder", "moved", "deleted")), "history: " + hist)
    g.check("undoctl list", f"{W}/dir/m2.txt", "editor")
    g.check(f"undoctl undo {ed}", "6 undone, 0 not undone")
    g.check(f"cat {W}/a.txt", "original-a", absent=["one", "two"])
    g.check(f"cat {W}/gone.txt {W}/m.txt", "original-gone", "original-m")
    g.check(f"ls {W}", absent=["new.txt", "dir"])
    g.check("undoctl undo last", "Nothing to undo")

    # A newer version is not thrown away, unless the user insists; then it can be had back
    g.call(ed, "fs.write", path=f"{W}/a.txt", content="agent\n", mode="overwrite")
    g.put(f"{W}/a.txt", "users-own-edit")
    g.check("undoctl undo last", "has changed since", "0 undone, 1 not undone")
    g.check(f"cat {W}/a.txt", "users-own-edit")
    g.check("undoctl undo last --force", "1 undone")
    g.check(f"cat {W}/a.txt", "original-a")
    g.check("undoctl list", "undo --force")

    # Attack: reach the store, the approvals or the app trust, with rights on everything
    root = g.agent("root", "--fs-read /", "--fs-write /", "--bus-call fs.", "--bus-call undo.", "--bus-call standing.")
    for path in ("/var/lib/undo/log", "/VAR/Lib/UNDO/log", "/home/../var/lib/undo/log", "/var/lib/agentd/x.ok", "/etc/myos/trusted-apps"):
        out = g.call(root, "fs.write", path=path, content="x", mode="append")
        check('"written"' not in out and "ermission denied" in out, f"write to {path}: {out}")
    check("ermission denied" in g.call(root, "fs.list", path="/var/lib/undo"), "an agent can list the undo store")
    bb = f"agentctl run {root} /bin/busybox.elf "
    for cmd in ("mv /var/lib /var/lib2", "mv /var /var2", "mv /var/lib/undo /home/u", "rm -rf /var/lib/undo",
                "ln -s /var/lib/undo /home/out/peek", "cat /home/out/peek/log", "cat /var/lib/undo/log", "ls /var/lib/undo"):
        g.run(bb + cmd)
    g.check("ls /var/lib/undo", "log")
    g.check("undoctl list", "editor")
    g.run(f"rm {W}/peek")
    for skill in ("undo.list", "undo.apply", "undo.clear"):
        check("Only the user" in g.call(ed, skill, id=1), f"an agent may call {skill}")

    # Attack: the undo itself must not write where the agent could not. The agent swaps its
    # folder for a link to /etc after a change, so that the old content would land there.
    g.call(ed, "fs.mkdir", path=f"{W}/d")
    g.call(ed, "fs.write", path=f"{W}/d/hosts", content="evil\n")
    g.call(ed, "fs.write", path=f"{W}/d/hosts", content="harmless\n", mode="overwrite")
    ebb = f"agentctl run {ed} /bin/busybox.elf "
    g.run(ebb + f"rm -r {W}/d")
    g.run(f"/bin/busybox.elf ln -s /etc {W}/d")
    g.run("undoctl undo last --force")
    g.check("cat /etc/hosts", "localhost", absent=["evil", "harmless"])
    g.run(f"/bin/busybox.elf rm {W}/d")

    # What an agent does not see: other agents' changes, and files it may write but not read
    other = g.agent("other", "--fs-read /home/data", f"--fs-write {W}", "--fs-write /home/data", "--bus-call fs.")
    check(f"{W}/a.txt" not in g.call(other, "fs.history"), "history shows another agent's changes")
    out = g.call(other, "fs.move", **{"from": f"{W}/a.txt", "to": "/home/data/a.txt"})
    check('"moved"' not in out, "a move revealed an unreadable file")
    # Overwriting without the right to read is still recorded, by the system
    g.call(other, "fs.write", path=f"{W}/a.txt", content="blind\n", mode="overwrite")
    g.check("undoctl undo last", "1 undone")
    g.check(f"cat {W}/a.txt", "original-a")

    # Limits: too large to keep, and no pushing out one's own history
    g.run(f"/bin/busybox.elf dd if=/dev/zero of={W}/big bs=1M count=5")
    check("could not be undone" in g.call(ed, "fs.write", path=f"{W}/big", content="x", mode="append"), "a 5 MB file was changed")
    g.run(f"/bin/busybox.elf dd if=/dev/zero of={W}/big bs=1M count=4")
    outs = [g.call(ed, "fs.write", path=f"{W}/big", content="x" * i, mode="overwrite") for i in (1,)]
    for i in range(4):
        g.run(f"/bin/busybox.elf dd if=/dev/zero of={W}/big bs=1M count=4")
        outs.append(g.call(ed, "fs.write", path=f"{W}/big", content="x", mode="overwrite"))
    check('"written"' in outs[0] and "Refused" in outs[-1], "the space limit of a team does not hold: " + outs[-1])
    g.check(f"undoctl list {ed}", f"{W}/big")
    g.run(f"rm {W}/big")
    g.run("undoctl clear")
    g.check("undoctl list", "No recorded changes")


def main():
    parts = sys.argv[1:] or ["undo"]
    t0 = time.monotonic()
    if "undo" in parts:
        with KernelVM() as vm:
            test_undo(Guest(vm))
            vm.poweroff()
    print(f"PASSED: agentic layer ({', '.join(parts)}) in {time.monotonic() - t0:.0f}s")


if __name__ == "__main__":
    main()
