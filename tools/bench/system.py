#!/usr/bin/env python3
"""
Numbers of the whole system: boot time, size, memory in use, processor use while idle.

    system.py [--out DIR] [--runs 10]

Boot times are wall-clock times on the host from the start of QEMU to the first prompt on the serial port, so they
contain the firmware and, for MyOS, GRUB and its menu. "kernel" is the part from the first line of the kernel on.
Linux is started by QEMU itself (-kernel), without a boot loader; its number is the time until the start script runs.
"""

import argparse
import datetime
import json
import os
import re
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, ".."))
import run as bench  # noqa: E402
from vm_expect import PROMPT_RE, VMSession  # noqa: E402

ROOT = bench.ROOT


def boot(cmd, first, ready):
    """A running machine and the two times"""
    t0 = time.monotonic()
    vm = VMSession(cmd, echo=False)
    seen = None
    while not ready.search(vm.accum):
        vm._pump(0.002)
        if seen is None and first in vm.accum:
            seen = time.monotonic()
        if time.monotonic() - t0 > 60 or vm.proc.poll() is not None:
            vm.close()
            raise RuntimeError("did not boot: " + vm.accum[-800:])
    now = time.monotonic()
    return vm, now - t0, now - (seen or t0)


def cpu_seconds(pid):
    with open(f"/proc/{pid}/stat") as f:
        v = f.read().rsplit(")", 1)[1].split()
    return (int(v[11]) + int(v[12])) / os.sysconf("SC_CLK_TCK")


def idle_use(vm, seconds=10):
    """Share of one host processor that the idle guest takes"""
    time.sleep(4)
    a = cpu_seconds(vm.proc.pid)
    time.sleep(seconds)
    return (cpu_seconds(vm.proc.pid) - a) / seconds


def ask(vm, command):
    vm.cursor = len(vm.accum)
    start = vm.cursor
    vm.send_line(command + " ; echo 'E'ND-ASK")
    if vm.wait_for("END-ASK", timeout=30) is None:
        raise RuntimeError("no answer to " + command)
    return vm.accum[start:]


def frames_free(vm):
    return int(re.search(r"FramesFree:\s*(\d+)", ask(vm, "cat /proc/meminfo"))[1])


def write(page, path):
    with open(path) as f:
        d = json.load(f)
    g = d["guests"]
    names = list(g)

    def row(title, value):
        return f"| {title} | " + " | ".join(value(n) for n in names) + " |\n"

    def seconds(n, key):
        v = g[n].get(key)
        return f"{statistics.median(v):.2f} s ({min(v):.2f} to {max(v):.2f})" if v else ""

    def kb(n, key):
        v = g[n].get(key)
        return "not measured" if v is None else f"{v / 1024:.1f} MB" if v > 4096 else f"{v:.0f} KB"
    text = "| | " + " | ".join(names) + " |\n|:---|" + "---:|" * len(names) + "\n"
    text += row("Start of QEMU to the prompt", lambda n: seconds(n, "boot_s"))
    text += row("First line of the kernel to the prompt", lambda n: seconds(n, "boot_kernel_s"))
    size = {k.split()[0]: v for k, v in d["image_bytes"].items()}
    text += row("Kernel file", lambda n: f"{size[n] / 1024:.0f} KB" + (" (compressed)" if n == "linux" else ""))
    text += row("RAM in use at the prompt", lambda n: kb(n, "ram_used_at_prompt_kb"))
    text += row("RAM for each sleeping process", lambda n: kb(n, "ram_per_sleeping_process_kb"))
    text += row("Host processor use while idle", lambda n: f"{g[n]['idle_host_cpu']:.1%}")
    with open(page, encoding="utf-8") as f:
        old = f.read()
    new, n = re.subn(r"(<!-- system -->\n).*?(<!-- /system -->)", lambda m: m[1] + text + m[2], old, flags=re.S)
    assert n == 1, "no place in the page"
    with open(page, "w", encoding="utf-8", newline="\n") as f:
        f.write(new)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "bench_results", datetime.date.today().isoformat()))
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--write", nargs=2, metavar=("PAGE.md", "SYSTEM.json"), help="only put the table of a result into a page")
    args = ap.parse_args()
    if args.write:
        return write(*args.write)
    os.makedirs(args.out, exist_ok=True)
    result = {"host": bench.host(), "date": datetime.datetime.now().isoformat(timespec="seconds"), "system": bench.myos_version(), "guests": {}}
    with tempfile.TemporaryDirectory(dir="/var/tmp") as work:
        disk = os.path.join(work, "disk.img")
        bench.sh("cp", "--sparse=always", os.path.join(ROOT, "disk.img"), disk)
        tiny = os.path.join(work, "tiny.img")
        bench.sh("cp", os.path.join(ROOT, "myos-tiny.img"), tiny)
        kernel, initrd = bench.linux_files(work)
        shared = bench.machine(disk, False)
        kinds = {
            "myos": (shared + ["-cdrom", os.path.join(ROOT, "myos.iso"), "-boot", "d"], "[ok]", PROMPT_RE),
            "myos-tiny": (["qemu-system-x86_64", "-enable-kvm", "-cpu", "host", "-m", "2", "-vga", "none", "-net", "none", "-drive",
                           f"if=none,id=d0,file={tiny},format=raw", "-device", "virtio-blk-pci,drive=d0", "-serial", "stdio", "-display", "none"],
                          "[ok]", re.compile(r"[$#] $")),
            "linux": (shared + ["-kernel", kernel, "-initrd", initrd, "-append", "console=ttyS0 quiet mitigations=off bench_idle"],
                      "Linux", re.compile("BENCH-READY")),
        }
        for name, (cmd, first, ready) in kinds.items():
            total, inner = [], []
            for n in range(args.runs):
                vm, a, b = boot(cmd, first, ready)
                total.append(round(a, 3))
                inner.append(round(b, 3))
                if n < args.runs - 1:
                    vm.proc.kill()
                    vm.proc.wait()
            r = {"boot_s": total, "qemu_options": [os.path.basename(x) if x.startswith("/") else x for x in cmd[1:]], "idle_host_cpu": round(idle_use(vm), 4)}
            if name != "linux":
                r["boot_kernel_s"] = inner
            if name == "myos":
                free = frames_free(vm)
                r["ram_total_kb"] = 4 * int(re.search(r"FramesTotal:\s*(\d+)", ask(vm, "cat /proc/meminfo"))[1])
                r["ram_used_at_prompt_kb"] = r["ram_total_kb"] - 4 * free
                for _ in range(10):
                    ask(vm, "sleep 1000 &")
                r["ram_per_sleeping_process_kb"] = 4 * (free - frames_free(vm)) / 10
            elif name == "linux":
                m = re.search(r"Mem:\s+(\d+)\s+(\d+)\s+(\d+)\s+\d+\s+\d+\s+(\d+)", vm.accum)
                r["ram_total_kb"], r["ram_used_at_prompt_kb"] = int(m[1]), int(m[1]) - int(m[4])
                r["note"] = "RAM total leaves out what the kernel image itself takes"
            else:
                m = re.search(r"(\d+) KB used|used[^\d]*(\d+)", ask(vm, "free"))
                r["ram_used_at_prompt_kb"] = int(m[1] or m[2]) if m else None
            vm.proc.kill()
            vm.proc.wait()
            result["guests"][name] = r
            print(name, "boot", statistics.median(total), "s, kernel part", statistics.median(inner), "s,",
                  {k: v for k, v in r.items() if k not in ("boot_s", "boot_kernel_s", "qemu_options")}, flush=True)
        result["image_bytes"] = {
            "myos": os.path.getsize(os.path.join(ROOT, "isodir/boot/myos.bin")),
            "myos-tiny": os.path.getsize(os.path.join(ROOT, "build/tiny/iso/boot/myos.bin")),
            "linux (compressed)": os.path.getsize(kernel)}
        print(result["image_bytes"])
    with open(os.path.join(args.out, "system.json"), "w") as f:
        json.dump(result, f, indent=1)
        f.write("\n")


if __name__ == "__main__":
    main()
