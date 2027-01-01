#!/usr/bin/env python3
"""
What only MyOS has, and what needs its own setup:

    myos.py [--out DIR] [--parts bus,limits,models,desktop]

bus      myos_bench.c: intent bus, skills, agents, audit log, flow control, and model.complete with a model on the
         host that answers at once (tools/hostbridge.py, mock), so that only the way there and back is measured
limits   how many processes and threads, and what each costs, in MyOS and in Linux
models   llama.cpp: the same static program (llama-myos) in MyOS and in Linux, with each installed model
desktop  time from the start of QEMU until the desktop's window is there, and the memory in use then
"""

import argparse
import datetime
import json
import os
import re
import socket
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, ".."))
import run as bench  # noqa: E402
from vm_expect import VMSession, wait_tcp_port  # noqa: E402

ROOT = bench.ROOT
THIRDPARTY = os.environ.get("MYOS_THIRDPARTY_DIR", "/opt/myos-thirdparty")
MODELS = ("smollm2-135m-instruct-q4_k_m.gguf", "qwen2.5-0.5b-instruct-q4_k_m.gguf")


class Machine:
    """One guest with files on its disk"""

    def __init__(self, work, guest, linux, files, mem=bench.MEM, extra=(), iso="myos.iso", disk=None):
        self.guest = guest
        self.disk = os.path.join(work, f"{guest}-{time.monotonic_ns()}.img")
        bench.sh("cp", "--sparse=always", disk or os.path.join(ROOT, "disk.img"), self.disk)
        for name, path in files.items():
            bench.sh("mcopy", "-o", "-i", self.disk, path, "::" + name)
        cmd = bench.machine(self.disk, False, mem) + list(extra)
        if guest == "myos":
            cmd += ["-cdrom", os.path.join(ROOT, iso), "-boot", "d"]
        else:
            cmd += ["-kernel", linux[0], "-initrd", linux[1], "-append", "console=ttyS0 quiet panic=-1 mitigations=off"]
        self.started = time.monotonic()
        self.vm = VMSession(cmd, log_path=self.disk + ".log", echo=False)
        bench.pin(self.vm.proc.pid)

    def ready(self):
        ok = self.vm.wait_boot_ready(timeout=60) if self.guest == "myos" else self.vm.wait_for("BENCH-READY", timeout=60)
        if not ok:
            raise RuntimeError("did not boot: " + self.vm.accum[-1000:])

    def ask(self, command, timeout=60):
        self.vm.cursor = start = len(self.vm.accum)
        self.vm.send_line(command + " ; echo 'E'ND-ASK")
        if self.vm.wait_for("END-ASK", timeout=timeout) is None:
            raise RuntimeError(f"no answer to {command}: " + self.vm.accum[-800:])
        return self.vm.accum[start:]

    def stop(self):
        if self.guest == "myos":
            self.vm.poweroff(timeout=20)
        elif self.vm.wait_for("BENCH-OFF", timeout=600):
            time.sleep(1)
        self.vm.close()

    def fetch(self, name):
        out = self.disk + ".fetched"
        bench.sh("mcopy", "-o", "-i", self.disk, "::" + name, out)
        with open(out, errors="replace") as f:
            text = f.read()
        os.unlink(self.disk)
        return text


def script(work, *lines):
    path = os.path.join(work, "run.sh")
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    return path


def samples(text):
    out = {}
    for line in text.splitlines():
        name, unit, *rest = line.split() if len(line.split()) > 2 else (line.strip(), "error", "no result")
        out[name] = {"error": " ".join(rest)} if unit == "error" else {"unit": unit, "samples": [float(x) for x in rest]}
    return out


def part_bus(work, _linux):
    exe = os.path.join(work, "myos_bench")
    bench.sh(os.path.join(ROOT, "tools/myos-gcc"), "-O2", "-I", HERE, os.path.join(HERE, "myos_bench.c"), "-o", exe)
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    bridge = subprocess.Popen([sys.executable, os.path.join(ROOT, "tools/hostbridge.py"), "--port", str(port), "--backend", "mock"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        if not wait_tcp_port("127.0.0.1", port):
            raise RuntimeError("no host bridge")
        m = Machine(work, "myos", None, {"/home/mybench": exe}, extra=["-serial", f"tcp:127.0.0.1:{port}"])
        m.ready()
        time.sleep(5)  # until the services have registered
        m.vm.send_line("/home/mybench /home/mybench.out")
        if m.vm.wait_for("BENCH-DONE", timeout=240) is None:
            raise RuntimeError("not finished: " + m.vm.accum[-1000:])
        m.stop()
        return samples(m.fetch("/home/mybench.out"))
    finally:
        bridge.kill()


def part_limits(work, linux):
    exe, out = os.path.join(work, "bench"), {}
    bench.sh("musl-gcc", "-static", "-O2", "-idirafter", "/usr/include", "-idirafter", "/usr/include/x86_64-linux-gnu",
             os.path.join(HERE, "bench.c"), "-o", exe)
    for guest in ("myos", "linux"):
        files = {"/home/bench": exe}
        if guest == "linux":
            files["/home/run.sh"] = script(work, "/mnt/home/bench /mnt/home/limits.out /mnt/home /dev/shm --limits 5000")
        m = Machine(work, guest, linux, files)
        m.ready()
        if guest == "myos":
            time.sleep(3)
            m.vm.send_line("/home/bench /home/limits.out /home /dev/shm --limits 5000")
        if m.vm.wait_for("BENCH-DONE", timeout=100) is None:
            raise RuntimeError("not finished: " + m.vm.accum[-1000:])
        m.stop()
        out[guest] = {k: {"value": float(v), "unit": u, "note": n.strip()}
                      for k, u, v, n in re.findall(r"(\w+) (count|KB) ([-\d.]+)(.*)", m.fetch("/home/limits.out"))}
    return out


def requests(pairs):
    """Pairs with a common start of some 200 tokens: the first of each pair begins differently, the second repeats it"""
    rules = " ".join(f"Rule {n}: the assistant reads the file, checks the date, and writes a short answer in plain words." for n in range(1, 9))
    out = []
    for n in range(pairs):
        start = f"Case {n * 7919 % 1000}. {rules} Question: "
        out.append({"prompt": start + "what does the first rule say about the file?", "max_tokens": 32, "temp": 0.0})
        out.append({"prompt": start + "why should an answer be short?", "max_tokens": 32, "temp": 0.0})
    return out


def part_models(work, linux):
    out = {}
    req = os.path.join(work, "requests")
    with open(req, "w") as f:
        f.writelines(json.dumps(r) + "\n" for r in requests(16))
    for model in MODELS:
        path = os.path.join(THIRDPARTY, "models", model)
        if not os.path.exists(path):
            out[model] = {"error": "not installed"}
            continue
        with open(path, "rb") as f:
            entry = {"sha256": bench.hashlib.file_digest(f, "sha256").hexdigest()}
        for guest in ("myos", "linux"):
            files = {"/home/llama": os.path.join(THIRDPARTY, "llama-myos-avx2.elf"), "/home/requests": req, "/var/models/m.gguf": path}
            p = "/mnt" if guest == "linux" else ""
            command = f"{p}/home/llama --serve --model {p}/var/models/m.gguf --threads 1 --ctx 1024 < {p}/home/requests > {p}/home/answers"
            if guest == "linux":
                files["/home/run.sh"] = script(work, command, "echo LLAMA-DONE")
            m = Machine(work, guest, linux, files, mem="2048")
            m.ready()
            if guest == "myos":
                time.sleep(3)
                m.vm.send_line(command + " ; echo 'L'LAMA-DONE")
            if m.vm.wait_for("LLAMA-DONE", timeout=600) is None:
                raise RuntimeError("not finished: " + m.vm.accum[-1000:])
            m.stop()
            lines = [json.loads(x) for x in m.fetch("/home/answers").splitlines() if x.startswith("{")]
            done = [x for x in lines if x["type"] == "done"]
            cold, warm = done[0::2], done[1::2]
            entry[guest] = {
                "answers": len(done), "errors": [x for x in lines if x["type"] == "error"],
                "generation_tokens_per_s": [round(x["tok_per_sec"], 2) for x in done if x["usage"]["out"] > 4],
                "prompt_tokens_per_s": [round((x["usage"]["in"] - x["kv_reused"]) * 1000 / x["prompt_ms"], 2) for x in cold if x["prompt_ms"] > 0],
                "prompt_ms_new": [round(x["prompt_ms"], 1) for x in cold], "prompt_ms_same_start": [round(x["prompt_ms"], 1) for x in warm],
                "prompt_tokens": [x["usage"]["in"] for x in done], "reused_tokens": [x["kv_reused"] for x in done],
                "worker_memory_mb": max(x["rss_mb"] for x in done) if done else None,
                "texts_sha256": bench.hashlib.sha256("".join(x["text"] for x in done).encode()).hexdigest()}
        out[model] = entry
        print(model, {g: (statistics.median(entry[g]["generation_tokens_per_s"]), statistics.median(entry[g]["prompt_ms_new"]),
                          statistics.median(entry[g]["prompt_ms_same_start"])) for g in ("myos", "linux")}, flush=True)
    return out


def part_desktop(work, _linux, runs=10):
    times, used = [], []
    for _ in range(runs):
        m = Machine(work, "myos", None, {}, iso="myos-desktop.iso")
        m.ready()
        # The question itself takes about 40 ms, so the time is that much too long at most
        while 'APP "desktop"' not in m.ask("wmctl list"):
            if time.monotonic() - m.started > 60:
                raise RuntimeError("no desktop: " + m.vm.accum[-1000:])
        times.append(round(time.monotonic() - m.started, 3))
        time.sleep(3)
        text = m.ask("cat /proc/meminfo")
        total, free = (int(re.search(k + r":\s*(\d+)", text)[1]) for k in ("FramesTotal", "FramesFree"))
        used.append(4 * (total - free))
        m.vm.proc.kill()
        m.vm.close()
        os.unlink(m.disk)
    return {"boot_to_desktop_s": times, "ram_used_kb": used}


def write(page, folder):
    """Put the tables of the results in a folder into a page"""
    def load(name):
        with open(os.path.join(folder, name + ".json")) as f:
            return json.load(f)

    def put(text, name, new):
        text, n = re.subn(rf"(<!-- {name} -->\n).*?(<!-- /{name} -->)", lambda m: m[1] + new + m[2], text, flags=re.S)
        assert n == 1, "no place for " + name
        return text

    def us(r, mhz, pick=statistics.median):
        v = pick(r["samples"]) / mhz
        return f"{v * 1000:.0f} ns" if v < 10 else f"{v:.1f} µs" if v < 1000 else f"{v / 1000:.1f} ms"
    bus, mhz = load("myos-bus"), load("myos-bus")["host"]["tsc_mhz"]
    before = load("../" + "2026-12-31" + "/myos-bus")["results"]
    t = "| | median | worst | samples | before the improvements |\n|:---|---:|---:|---:|---:|\n"
    for name, r in bus["results"].items():
        if "error" in r:
            t += f"| {name} | failed: {r['error']} | | | |\n"
            continue
        t += f"| {name} | {us(r, mhz)} | {us(r, mhz, max)} | {len(r['samples'])} | "
        t += (us(before[name], mhz) if "samples" in before.get(name, {}) else "") + " |\n"
    limits = load("myos-limits")["results"]
    u = "| | MyOS | Linux |\n|:---|---:|---:|\n"
    for key, title in (("max_processes", "More processes"), ("max_threads", "More threads"), ("process_memory", "Memory for each forked process that sleeps"),
                       ("thread_memory", "Memory for each sleeping thread")):
        def cell(guest, key=key):
            v = limits[guest][key]
            return f"{v['value']:.0f} KB" if v["unit"] == "KB" else f"{v['value']:.0f}" + (" (stopped there)" if "stopped" in v["note"] else "")
        u += f"| {title} | {cell('myos')} | {cell('linux')} |\n"
    d = load("myos-desktop")["results"]
    b = d["boot_to_desktop_s"]
    u += f"| Start of QEMU to the desktop | {statistics.median(b):.2f} s ({min(b):.2f} to {max(b):.2f}) | |\n"
    u += f"| RAM in use with the desktop | {statistics.median(d['ram_used_kb']) / 1024:.1f} MB | |\n"
    has_models = os.path.exists(os.path.join(folder, "myos-models.json"))
    w = "| | MyOS | Linux | ratio |\n|:---|---:|---:|---:|\n"
    for model, r in (load("myos-models")["results"] if has_models else {}).items():
        if "error" in r:
            continue
        a, c = r["myos"], r["linux"]
        w += f"| **{model}** | | | |\n"
        for key, title, unit in (("generation_tokens_per_s", "Writing", "tokens/s"), ("prompt_tokens_per_s", "Reading a new prompt", "tokens/s"),
                                 ("prompt_ms_new", "Prompt with a new start", "ms"), ("prompt_ms_same_start", "Prompt with the same start as the one before", "ms")):
            x, y = statistics.median(a[key]), statistics.median(c[key])
            w += f"| {title} | {x:.0f} {unit} | {y:.0f} {unit} | {(y / x if 'tokens' in unit else x / y):.2f} |\n"
        w += f"| Memory, as the worker reports it | {a['worker_memory_mb']} MB | {c['worker_memory_mb']} MB | |\n"
    w = w if has_models else ""
    with open(page, encoding="utf-8") as f:
        text = f.read()
    for name, new in (("bus", t), ("limits", u), ("models", w)):
        if new:
            text = put(text, name, new)
    with open(page, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def main():
    parts = {"bus": part_bus, "limits": part_limits, "models": part_models, "desktop": part_desktop}
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "bench_results", datetime.date.today().isoformat()))
    ap.add_argument("--parts", default=",".join(parts))
    ap.add_argument("--write", nargs=2, metavar=("PAGE.md", "DIR"), help="only put the tables of stored results into a page")
    args = ap.parse_args()
    if args.write:
        return write(*args.write)
    os.makedirs(args.out, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        linux = bench.linux_files(work) if set(args.parts.split(",")) & {"limits", "models"} else None
        for name in args.parts.split(","):
            r = {"guest": "myos", "system": bench.myos_version(), "host": bench.host(),
                 "date": datetime.datetime.now().isoformat(timespec="seconds"), "results": parts[name](work, linux)}
            with open(os.path.join(args.out, f"myos-{name}.json"), "w") as f:
                json.dump(r, f, separators=(",", ":"))
                f.write("\n")
            print(name, "done", flush=True)


if __name__ == "__main__":
    main()
