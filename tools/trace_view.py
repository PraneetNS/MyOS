#!/usr/bin/env python3
"""
Look at what `trace` recorded in MyOS.

    trace_view.py TRACE.txt                  where the time went: per thread, idle, system calls, disk, locks
    trace_view.py TRACE.txt --json OUT.json  for chrome://tracing and https://ui.perfetto.dev
    trace_view.py TRACE.txt --svg OUT.svg    a timeline: [--from MS] [--to MS] choose a part
"""

import argparse
import collections
import html
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def signed(v):
    return v - (1 << 64) if v >> 63 else v


def text(v):
    return v.to_bytes(8, "little").rstrip(b"\0").decode(errors="replace")


def syscall_names():
    names = {}
    with open(os.path.join(HERE, "../src/syscall_table.c")) as f:
        rows = re.findall(r"\{\s*(\w+),\s*\"(\w+)\"", f.read())
    numbers = {}
    for header in ("../src/syscall.h", "../libmyos/include/myos_syscalls.h", "../src/syscall_table.h"):
        path = os.path.join(HERE, header)
        if os.path.exists(path):
            with open(path) as f:
                numbers.update(re.findall(r"^#define\s+(\w+)\s+(\w+)", f.read(), re.M))
    for macro, name in rows:
        for _ in range(4):  # SYS_STAT is __NR_stat is 4
            macro = numbers.get(macro, macro)
        if macro.isdigit():
            names[int(macro)] = name
    return names


class Trace:
    def __init__(self, path):
        self.names, self.events = {0: "kernel"}, []
        with open(path) as f:
            head = f.readline()
            m = re.match(r"TRACE khz=(\d+) lost=(\d+)", head)
            if not m:
                sys.exit(path + " is not from trace")
            self.khz, self.lost = int(m[1]), int(m[2])
            for line in f:
                p = line.split()
                if len(p) == 5:
                    self.events.append((int(p[0], 16), int(p[1]), p[2], int(p[3], 16), int(p[4], 16)))
        self.events.sort(key=lambda e: e[0])
        self.start = self.events[0][0] if self.events else 0
        self.end = self.events[-1][0] if self.events else 0
        self.calls = syscall_names()
        for t, tid, kind, a, b in self.events:
            if kind == "name":
                self.names[tid] = (text(a) + text(b)) or "?"

    def us(self, t):
        return (t - self.start) * 1000 / self.khz

    def name(self, tid):
        return f"{self.names.get(tid, '?')} ({tid})"

    def spans(self):
        """(start, end, thread, category, name, detail)"""
        open_ = {}
        for t, tid, kind, a, b in self.events:
            if kind == "syscall":
                open_[tid, "syscall"] = (t, self.calls.get(a, str(a)), a)
            elif kind == "sysret":
                s = open_.pop((tid, "syscall"), None)
                if s and s[2] == a:
                    r = signed(b)
                    yield s[0], t, tid, "syscall", s[1], f"result {r}"
            elif kind in ("fault", "irq", "block"):
                open_[tid if kind != "irq" else -1, kind] = (t, a, b)
            elif kind in ("fault_end", "irq_end", "block_end"):
                what = kind[:-4]
                s = open_.pop((tid if what != "irq" else -1, what), None)
                if s:
                    if what == "block":
                        name = "flush" if s[2] >> 33 else ("write" if s[2] >> 32 else "read") + f" {(s[2] & 0xFFFFFFFF) // 2} KB"
                        yield s[0], t, tid, "disk", name, f"sector {s[1]}"
                    else:
                        yield s[0], t, tid, what, "page fault" if what == "fault" else f"interrupt {s[1]}", hex(s[1])
            elif kind == "lock_wait":
                open_.setdefault((tid, "lock", a), (t, text(b)))
            elif kind == "lock_got":
                s = open_.pop((tid, "lock", a), None)
                if s:
                    yield s[0], t, tid, "lock", "wait for " + s[1], ""

    def running(self):
        """(start, end, thread) in which a thread has the processor; -1 is an idle processor"""
        at, who, idle = self.start, self.events[0][1] if self.events else 0, False
        for t, tid, kind, a, _ in self.events:
            if kind == "switch":
                yield at, t, -1 if idle or who == 0 else who # thread 0 only waits
                at, who, idle = t, signed(a), False
            elif kind == "idle":
                yield at, t, -1 if idle or who == 0 else who
                at, idle = t, bool(a)
        yield at, self.end, -1 if idle or who == 0 else who


def summary(tr):
    total = max(1, tr.end - tr.start)
    print(f"{len(tr.events)} events in {tr.us(tr.end) / 1000:.2f} ms" + (f", {tr.lost} older ones were lost" if tr.lost else ""))
    run = collections.Counter()
    for a, b, who in tr.running():
        run[who] += b - a
    print("\nProcessor")
    for who, t in run.most_common(12):
        print(f"  {t / total:6.1%} {tr.us(tr.start + t):12.1f} us  {'idle' if who == -1 else tr.name(who)}")
    kinds = collections.defaultdict(lambda: [0, 0, 0])
    for a, b, _, cat, name, _ in tr.spans():
        k = kinds[cat, re.sub(r" \d+ KB", "", name)]
        k[0] += 1
        k[1] += b - a
        k[2] = max(k[2], b - a)
    print("\nWhat                                  count     total us   average us   longest us")
    for (cat, name), (n, t, m) in sorted(kinds.items(), key=lambda x: -x[1][1])[:25]:
        print(f"  {cat + ': ' + name:34} {n:7} {t * 1000 / tr.khz:12.1f} {t * 1000 / tr.khz / n:12.2f} {m * 1000 / tr.khz:12.1f}")
    count = collections.Counter(k for _, _, k, _, _ in tr.events)
    print("\nEvents: " + ", ".join(f"{k} {n}" for k, n in count.most_common()))


def chrome(tr, path):
    out = [{"ph": "M", "pid": 1, "tid": tid if tid >= 0 else 100000 - tid, "name": "thread_name", "args": {"name": tr.name(tid)}} for tid in tr.names]
    out.append({"ph": "M", "pid": 0, "tid": 0, "name": "process_name", "args": {"name": "Processor"}})
    out.append({"ph": "M", "pid": 1, "tid": 0, "name": "process_name", "args": {"name": "Threads"}})
    for a, b, who in tr.running():
        if who != -1 and b > a:
            out.append({"ph": "X", "pid": 0, "tid": 0, "ts": tr.us(a), "dur": (b - a) * 1000 / tr.khz, "name": tr.name(who), "cat": "sched"})
    for a, b, tid, cat, name, detail in tr.spans():
        out.append({"ph": "X", "pid": 1, "tid": tid if tid >= 0 else 100000 - tid, "ts": tr.us(a), "dur": (b - a) * 1000 / tr.khz, "name": name, "cat": cat,
                    "args": {"detail": detail}})
    for t, tid, kind, a, _ in tr.events:
        if kind == "wake":
            out.append({"ph": "i", "s": "t", "pid": 1, "tid": tid if tid >= 0 else 100000 - tid, "ts": tr.us(t), "name": "wakes " + tr.name(signed(a)), "cat": "sched"})
        elif kind.startswith("net_"):
            out.append({"ph": "i", "s": "g", "pid": 1, "tid": 0, "ts": tr.us(t), "name": f"{kind} {a}", "cat": "net"})
    with open(path, "w") as f:
        json.dump({"traceEvents": out, "displayTimeUnit": "ns"}, f)


def timeline(tr, path, first, last):
    lo, hi = tr.start + int(first * tr.khz), min(tr.end, tr.start + int(last * tr.khz)) if last else tr.end
    span, width, left, row = max(1, hi - lo), 1180, 190, 18
    colors = {"run": "#5b8def", "syscall": "#8bc48a", "fault": "#e0a030", "disk": "#c06060", "lock": "#b070c0", "irq": "#999999"}
    seen = {}
    for a, b, who in tr.running():
        if who != -1 and b > lo and a < hi:
            seen[who] = seen.get(who, 0) + b - a
    lanes = {tid: i for i, tid in enumerate(sorted(seen, key=lambda x: -seen[x])[:30])}
    boxes = []

    def box(a, b, tid, cat, name, y, h):
        if tid in lanes and b > lo and a < hi:
            x = left + (max(a, lo) - lo) / span * width
            w = max(0.4, (min(b, hi) - max(a, lo)) / span * width)
            boxes.append(f'<rect x="{x:.1f}" y="{40 + lanes[tid] * row * 2 + y}" width="{w:.1f}" height="{h}" fill="{colors[cat]}">'
                         f'<title>{html.escape(name)}: {(b - a) * 1000 / tr.khz:.1f} us</title></rect>')
    for a, b, who in tr.running():
        box(a, b, who, "run", "runs", 0, 14)
    for a, b, tid, cat, name, _ in tr.spans():
        if cat != "irq":
            box(a, b, tid, cat, name, 16, 12)
    if len(boxes) > 60000:
        sys.exit("too many events for a picture: choose a part with --from and --to")
    height = 60 + len(lanes) * row * 2
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{left + width + 10}" height="{height}" font-family="monospace" font-size="11">',
           '<rect width="100%" height="100%" fill="#fff"/>',
           f'<text x="8" y="16">{(hi - lo) / tr.khz:.2f} ms</text>']
    for i, (n, c) in enumerate((k, v) for k, v in colors.items() if k != "irq"):
        out.append(f'<rect x="{left + i * 90}" y="7" width="10" height="10" fill="{c}"/><text x="{left + 14 + i * 90}" y="16">{n}</text>')
    out += [f'<text x="4" y="{52 + i * row * 2}">{html.escape(tr.name(t)[:27])}</text>' for t, i in lanes.items()]
    with open(path, "w") as f:
        f.write("\n".join(out + boxes) + "\n</svg>\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--json")
    ap.add_argument("--svg")
    ap.add_argument("--from", dest="first", type=float, default=0)
    ap.add_argument("--to", dest="last", type=float, default=0)
    a = ap.parse_args()
    tr = Trace(a.file)
    if a.json:
        chrome(tr, a.json)
    if a.svg:
        timeline(tr, a.svg, a.first, a.last)
    if not a.json and not a.svg:
        summary(tr)


if __name__ == "__main__":
    main()
