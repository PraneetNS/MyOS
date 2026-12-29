#!/usr/bin/env python3
"""
End-to-end test of the AI path: ask -> agentrun -> intentd -> modeld -> COM2 ->
hostbridge -> (fake) Claude API, and tool calls back through skilld.

Two independent VMs run side by side. Usage: test_ai_loop.py [--disk disk.img]
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from fake_claude import FakeClaude  # noqa: E402
from vm_expect import VMSession, build_qemu_cmd, wait_tcp_port  # noqa: E402


def free_port():
    import socket
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class VM:
    def __init__(self, work, name, disk, serial2=None, mem="256"):
        self.log = os.path.join(work, name + ".log")
        img = os.path.join(work, name + ".img")
        subprocess.run(["cp", "--sparse=always", disk, img], check=True)
        self.vm = VMSession(build_qemu_cmd(disk=img, iso=os.path.join(HERE, "..", "myos.iso"), mem=mem,
                                           serial2=serial2), log_path=self.log, echo=False)
        if not self.vm.wait_boot_ready(timeout=180, wait_daemons=True):
            raise AssertionError(f"{name}: did not boot")

    def expect(self, marker, timeout=40):
        if self.vm.wait_for(marker, timeout=timeout) is None:
            raise AssertionError(f"timed out waiting for {marker!r}; tail:\n{self.vm.accum[-1500:]}")

    def cmd(self, line, *markers, timeout=40):
        start = len(self.vm.accum)
        self.vm.cursor = start
        self.vm.run_cmd(line, timeout=timeout)
        out = self.vm.accum[start:]
        for m in markers:
            if m not in out:
                raise AssertionError(f"`{line}`: missing {m!r} in:\n{out[-1500:]}")
        return out


def check(ok, why):
    if not ok:
        raise AssertionError(why)


def with_model(work, disk):
    api = FakeClaude()
    srv = api.serve()
    port = free_port()
    env = dict(os.environ, ANTHROPIC_API_KEY="test-key",
               ANTHROPIC_BASE_URL=f"http://127.0.0.1:{srv.server_port}")
    env.pop("ANTHROPIC_MODEL", None)
    env.pop("ANTHROPIC_EFFORT", None)
    with open(os.path.join(work, "bridge.log"), "w") as blog:
        bridge = subprocess.Popen([sys.executable, os.path.join(HERE, "hostbridge.py"), "--port", str(port),
                                   "--backend", "anthropic"], stdout=blog, stderr=subprocess.STDOUT, env=env)
    vm = None
    try:
        check(wait_tcp_port("127.0.0.1", port), "bridge did not start")
        g = VM(work, "model", disk, serial2=f"tcp:127.0.0.1:{port}")
        vm = g.vm

        g.cmd("ask what is using memory", "> sys.processes", "PROCESSES-SEEN")

        # One conversation: write, read back, then a sensitive call refused and allowed
        vm.send_line("ask")
        g.expect("ask> ")
        vm.send_line("save a note")
        g.expect("NOTE-SAVED-AND-VERIFIED")
        g.expect("ask> ")
        vm.send_line("delete it")
        g.expect('wants to run: fs.delete {"path":"/home/out/note.txt"}')
        g.expect("Allow it? [y/N] ")
        vm.send_line("n")
        g.expect("DELETE-REFUSED")
        g.expect("ask> ")
        vm.send_line("delete it now")
        g.expect("Allow it? [y/N] ")
        vm.send_line("y")
        g.expect("DELETE-DONE")
        g.expect("ask> ")
        vm.send_line("exit")
        check(vm.wait_prompt(timeout=20), "no shell prompt after exit")
        check("note.txt" not in g.cmd("ls /home/out"), "approved delete did not happen")

        # The kernel, not the model, decides what the assistant may touch
        g.cmd("ask show me the secret", "SANDBOX-HELD")
        g.cmd("ask try badargs", "SCHEMA-ENFORCED")
        g.cmd("ask --read / do the long job", "LONG-JOB-COMPACTED", timeout=60)

        # Every ask must give its agent slot back (the kernel has 32)
        for _ in range(3):
            g.cmd("ask hello", "UNSCRIPTED")
        g.cmd("cat /proc/agents/log | tail -n 3")
        left = g.cmd("ps")
        check("agentrun" not in left, "an assistant process was left behind")
        out = g.cmd("cat /home/out/note.txt")
        check("line two" not in out, "deleted note is still readable")

        check(not api.problems, f"the API rejected requests: {api.problems}")
        replayed = sum(1 for r in api.requests for m in r["messages"]
                       if isinstance(m["content"], list) and m["content"][0].get("type") == "thinking")
        check(replayed > 0, "thinking blocks were never replayed")
        first = api.requests[0]
        names = {t["name"] for t in first["tools"]}
        check({"fs_read", "fs_write", "fs_delete", "sys_processes", "mem_search"} <= names, f"tools offered: {names}")
        read = next(t for t in first["tools"] if t["name"] == "fs_read")
        check("path" in read["input_schema"]["properties"], "schema did not reach the model")
        check(first["model"] == "claude-opus-5-6" and first["system"].startswith("You are the assistant"), "bad request head")

        # A bridge failure must be reported, not shown as an answer
        srv.shutdown()
        srv.server_close()
        out = g.cmd("ask hello again", "could not answer")
        check("unreachable" in out, f"cause is missing: {out}")
        vm.poweroff()
        with open(g.log, "rb") as f:
            check(b"test-key" not in f.read(), "the API key reached the guest")
    finally:
        if vm:
            vm.close()
        bridge.kill()


def without_model(work, disk):
    g = VM(work, "nomodel", disk, mem="128")
    try:
        g.cmd("ask hello", "No model is connected")
        g.cmd("intentctl list", "fs.write", "sys.processes", "mem.search", "net.http")
        g.cmd("""intentctl call fs.read '{"path":"/home/demo.lua"}'""", '"content"')
        g.cmd("""intentctl call fs.read '{"path":"relative"}'""", "must be an absolute path")
        g.cmd("""intentctl call fs.write '{"path":"/tmp/a.txt","content":"one"}'""", '"written":3')
        g.cmd("""intentctl call fs.write '{"path":"/tmp/a.txt","content":"two"}'""", "already exists")
        g.cmd("""intentctl call fs.write '{"path":"/tmp/a.txt","content":"two","mode":"append"}'""", '"written":3')
        g.cmd("cat /tmp/a.txt", "onetwo")
        g.cmd("""intentctl call fs.read '{"path":"/bin/sh.elf"}'""", "binary file")
        g.cmd("""intentctl call fs.read '{"path":"/etc/ssl/certs/ca-bundle.crt"}'""", '"next_offset":8000')
        g.cmd("intentctl call sys.time", "UTC")
        g.vm.poweroff()
    finally:
        g.vm.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--disk", default=os.path.join(HERE, "..", "disk.img"))
    ap.add_argument("--keep", action="store_true", help="keep logs")
    args = ap.parse_args()
    work = tempfile.mkdtemp(prefix="myos_ai_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
    failed = []

    def run(fn):
        try:
            fn(work, args.disk)
            print(f"PASSED: {fn.__name__}", flush=True)
        except Exception as e:
            failed.append(fn.__name__)
            print(f"FAILED: {fn.__name__}: {type(e).__name__}: {e}", flush=True)

    threads = [threading.Thread(target=run, args=(f,)) for f in (with_model, without_model)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if failed and os.path.exists(os.path.join(work, "bridge.log")):
        print("--- bridge log ---")
        print("".join(open(os.path.join(work, "bridge.log")).readlines()[-30:]))
    if args.keep:
        print("logs:", work)
    else:
        shutil.rmtree(work, ignore_errors=True)
    if failed:
        sys.exit(1)
    print("ALL AI LOOP TESTS PASSED")


if __name__ == "__main__":
    main()
