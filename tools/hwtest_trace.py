#!/usr/bin/env python3
"""
Trace points, profiler and system call statistics: do they say what happened, are they really off when
they are off, do they survive heavy use, and are they closed to agents?

    hwtest_trace.py --stacks    for a kernel made with PROFILE=1: whole kernel stacks too
    hwtest_trace.py --agents    only the test with agents
"""

import concurrent.futures
import json
import os
import re
import subprocess
import sys
import tempfile
import xml.dom.minidom

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import flamegraph  # noqa: E402
import trace_view  # noqa: E402
from kernel_vm import KernelVM, kvm_available  # noqa: E402

KERNEL = os.path.join(HERE, "..", "isodir/boot/myos.bin")


def need(ok, why):
    if not ok:
        raise AssertionError(why)


def fetch(vm, work, name):
    path = os.path.join(work, name)
    subprocess.run(["mcopy", "-o", "-i", vm.disk, "::/home/" + name, path], check=True)
    return path


def healthy(vm):
    for word in ("PAGE FAULT", "PANIC", "ASSERTION"):
        need(word not in vm.console, vm.console[-3000:])


def sites(text):
    m = re.search(r"sites=(\d+) on=(\d+)", text)
    need(m, "no numbers of trace points in:\n" + text[-800:])
    return int(m[1]), int(m[2])


def test_trace(work):
    with KernelVM() as vm:
        total, on = sites(vm.run("head -n 1 /proc/trace"))
        need(total >= 20 and on == 0, f"{on} of {total} trace points are on after the start")
        _, on = sites(vm.run("trace -o /home/t0 head -n 1 /proc/trace"))
        need(on == total, f"only {on} of {total} are on while tracing")
        # A known story: two processes, a pipe, a wait of 0.3 s, and a file that goes to the disk
        vm.run("trace -k 8192 -o /home/t1 ash -c 'echo hello | cat > /home/story; sync; sleep 0.3; cat /home/story'")
        _, on = sites(vm.run("head -n 1 /proc/trace"))
        need(on == 0, f"{on} trace points are still on after the end")
        out = vm.run("trace -c ash -c 'true; true; true'")
        need(re.search(r"^fork\s+\d+", out, re.M) or re.search(r"^clone\s+\d+", out, re.M) or re.search(r"^vfork\s+\d+", out, re.M),
             "no fork in the statistics:\n" + out[-1500:])
        need("on=0" in vm.run("head -n 1 /proc/syscalls"), "the statistics are still on")
        vm.check("trace -e nonsense true", "Usage")
        healthy(vm)
        vm.poweroff()
        files = [fetch(vm, work, n) for n in ("t0", "t1")]
    tr = trace_view.Trace(files[1])
    need(tr.lost == 0 and len(tr.events) > 100, f"{len(tr.events)} events, {tr.lost} lost")
    kinds = {e[2] for e in tr.events}
    for kind in ("name", "syscall", "sysret", "switch", "wake", "fault", "fault_end", "irq", "irq_end", "block", "block_end"):
        need(kind in kinds, f"no event {kind}; there are {sorted(kinds)}")
    spans = list(tr.spans())
    need(all(b >= a for a, b, *_ in spans), "something ended before it began")
    # MyOS ends a sleep up to one tick (10 ms) too early
    sleeps = [(b - a) / tr.khz for a, b, _, cat, name, _ in spans if cat == "syscall" and "nanosleep" in name]
    need(any(285 <= ms <= 400 for ms in sleeps), f"the sleep of 300 ms is not there: {sleeps}")
    need(any(name.startswith("write") and cat == "disk" for _, _, _, cat, name, _ in spans), "no write to the disk")
    busy = sum(b - a for a, b, who in tr.running() if who != -1) / max(1, tr.end - tr.start)
    need(busy < 0.9, f"the processor was busy for {busy:.0%} although most of the time was a sleep")
    need(any("cat" in n or "busybox" in n for n in tr.names.values()), f"names: {tr.names}")
    trace_view.chrome(tr, work + "/t.json")
    with open(work + "/t.json") as f:
        need(len(json.load(f)["traceEvents"]) > 100, "empty JSON")
    trace_view.timeline(tr, work + "/t.svg", 0, 0)
    xml.dom.minidom.parse(work + "/t.svg")
    return f"{len(tr.events)} events"


def busy_program(work):
    src = os.path.join(work, "busy.c")
    with open(src, "w") as f:
        f.write("""#include <unistd.h>
        volatile unsigned long x;
        __attribute__((noinline)) void nothing(void) { __asm__ volatile (""); }
        /* It calls something, because GCC gives no frame to functions that do not */
        __attribute__((noinline)) void inner_loop(void) { nothing(); for (int i = 0; i < 3000; i++) x += i; __asm__ volatile (""); }
        __attribute__((noinline)) void outer_call(void) { inner_loop(); __asm__ volatile (""); }
        int main(void) { int p[2]; char b[4096] = {0}; if (pipe(p)) return 1;
            for (int i = 0; i < 40000; i++) { outer_call(); if (write(p[1], b, 4000) != 4000 || read(p[0], b, 4000) != 4000) return 2; } return 0; }
        """)
    exe = os.path.join(work, "busy")
    subprocess.run(["musl-gcc", "-static", "-O1", "-fno-omit-frame-pointer", "-fno-optimize-sibling-calls", src, "-o", exe], check=True)
    return exe


def test_profile(work, exe, counter):
    """The program spends its time in one function and in the pipe, whose loops run with interrupts switched off"""
    extra = [] if counter else ["-cpu", "host,-perfctr-core"]
    with KernelVM(files={"/home/busy": exe}, extra=extra) as vm:
        out = vm.run("prof -o /home/p /home/busy", timeout=60)
        by = re.search(r"prof: (\d+) samples by the (\w+)", out)
        need(by, out[-1500:])
        healthy(vm)
        vm.poweroff()
        path = fetch(vm, work, "p")
    _, samples = flamegraph.load(path, flamegraph.Symbols(KERNEL), [("busy", flamegraph.Symbols(exe))], "busy")
    need(len(samples) > 100, f"only {len(samples)} samples")
    text = flamegraph.top(samples, 10)
    share = {k: sum(k in s for _, s in samples) / len(samples) for k in ("inner_loop", "outer_call", "pipe_write_[k]", "pipe_read_[k]", "main")}
    need(share["inner_loop"] > 0.05 and share["outer_call"] >= share["inner_loop"] * 0.95, f"user stacks: {share}\n{text}")
    if by[2] == "counter":
        whole = sum("syscall_entry_[k]" in s for _, s in samples) / len(samples)
        need(whole > 0.7 or "--stacks" not in sys.argv, f"whole kernel stacks only in {whole:.0%}: {text}")
        need(share["pipe_write_[k]"] > 0.05 and share["pipe_read_[k]"] > 0.05, f"code without interrupts is not seen: {share}\n{text}")
        need(share["main"] > 0.8, f"the way from the kernel to the program is missing: {share}\n{text}")
    with open(work + "/f.svg", "w") as f:
        f.write(flamegraph.svg(samples, "test"))
    xml.dom.minidom.parse(work + "/f.svg")
    need(counter or by[2] == "timer", "the timer was not used")
    return f"{by[1]} samples by the {by[2]}"


def test_storm(_work):
    """Everything at once, at the highest speed, while processes come and go"""
    with KernelVM() as vm:
        out = vm.run("trace -k 256 -o /home/t prof -F 20000 -k 1024 -o /home/p trace -c proctest 4", timeout=60)
        need("PROCTEST PASSED" in out, out[-2500:])
        for _ in range(12):
            vm.run("trace -o /dev/null prof -F 5000 -o /dev/null true")
        for what in ("trace", "syscalls"):
            need(sites(vm.run(f"head -n 1 /proc/{what}"))[1] == 0, f"{what} is still on")
        healthy(vm)
        vm.poweroff()
    return "storm"


def test_agents(_work):
    with KernelVM() as vm:
        vm.run("agentctl create spy --fs-read / --fs-write / --exec /usr/bin --exec /bin")
        for f in ("trace", "profile", "syscalls"):
            vm.check(f"agentctl run 1 /usr/bin/cat /proc/{f} ; echo DONE", "DONE", absent=("khz=",))
        # Also not through a file that somebody else has opened for it
        vm.check("agentctl run 1 /usr/bin/cat < /proc/trace ; echo DONE", "DONE", absent=("khz=",))
        vm.check("head -n 1 /proc/trace", "khz=")
        healthy(vm)
        vm.poweroff()
    return "agents"


def main():
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        exe = busy_program(work)
        jobs = [(test_trace, (work,)), (test_agents, (work,)), (test_storm, (work,))]
        for counter in (True, False) if kvm_available() else ():
            sub = os.path.join(work, str(counter))
            os.mkdir(sub)
            jobs.append((test_profile, (sub, exe, counter)))
        if "--agents" in sys.argv:
            jobs = jobs[1:2]
        bad = 0
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            for (f, _), j in [(job, pool.submit(job[0], *job[1])) for job in jobs]:
                try:
                    print("passed:", f.__name__, "-", j.result(), flush=True)
                except Exception as e:
                    bad += 1
                    print(f"FAILED: {f.__name__}: {type(e).__name__}: {e}", flush=True)
    if bad:
        sys.exit(1)
    print("ALL TRACE TESTS PASSED")


if __name__ == "__main__":
    main()
