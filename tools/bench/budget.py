#!/usr/bin/env python3
"""
What MyOS may cost, and the short table in the README.

    budget.py DIR                      compare the results in DIR with budgets.json; exit status 1 if one is exceeded
    budget.py --write PAGE.md DIR      put the table of the budgets between <!-- budgets --> and <!-- /budgets -->
    budget.py --changes PAGE.md OLD.json DIR  put what changed since an older result between <!-- changes --> and <!-- /changes -->
    budget.py --readme README.md DIR   put the comparison with Linux between <!-- performance --> and <!-- /performance -->

The budgets hold for the machine named in budgets.json. On another one only the ratios to Linux mean something.
"""

import json
import os
import re
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import compare  # noqa: E402

README = [("System call that does nothing", "syscall_null"), ("Read the clock", "clock_gettime"), ("Sleep 1 ms", "sleep_1ms"),
          ("Switch between two processes", "switch_process"), ("fork and wait", "fork_wait"), ("fork, exec and wait", "fork_exec_wait"),
          ("Create a thread and join it", "thread_create_join"), ("First use of a page of memory", "fault_anon"),
          ("First use of a page of a file", "fault_file"), ("Pipe, 1 MB pieces", "pipe_1MB"), ("Unix socket, 64 KB pieces", "unix_64KB"),
          ("TCP inside the machine, 64 KB pieces", "tcp_64KB"), ("TCP round trip inside the machine", "tcp_rtt"),
          ("Read a file from start to end", "read_seq_disk"), ("Read a file at random places, 4 KB", "read_rand4k_disk"),
          ("Write a file from start to end", "write_seq_disk"), ("Write a file at random places, 4 KB", "write_rand4k_disk"),
          ("epoll with one descriptor", "epoll_1")]


def load(folder, name):
    with open(os.path.join(folder, name), encoding="utf-8") as f:
        return json.load(f)


def measured(folder):
    """name -> (value, unit) in the units of budgets.json"""
    bench, system = load(folder, "myos.json"), load(folder, "system.json")
    mhz = bench["host"]["tsc_mhz"]
    out = {}
    for name, r in bench["results"].items():
        if "samples" in r:
            v = compare.median(r)
            out[name] = (v * 1000 / mhz, "ns") if r["unit"] == "cycles" else (v * mhz / 1000, "MB/s")
    for guest in ("myos", "myos-tiny"):
        g = system["guests"][guest]
        out[f"boot of {guest}"] = (statistics.median(g["boot_s"]), "s")
        out[f"RAM at the prompt of {guest}"] = (g["ram_used_at_prompt_kb"], "KB")
        out[f"kernel file of {guest}"] = (system["image_bytes"][guest] / 1024, "KB")
        out[f"idle processor use of {guest}"] = (g["idle_host_cpu"] * 100, "%")
    return out


def check(folder):
    with open(os.path.join(HERE, "budgets.json"), encoding="utf-8") as f:
        limits = json.load(f)["limits"]
    values = measured(folder)
    rows = []
    for name, limit in limits.items():
        if name not in values:
            rows.append((name, limit, None, "", False))
            continue
        v, unit = values[name]
        rows.append((name, limit, v, unit, v >= limit if unit == "MB/s" else v <= limit))
    return rows


def number(v):
    return f"{v:,.0f}" if v >= 100 else f"{v:.3g}"


def table(rows):
    lines = ["| What | Budget | Measured | |", "|:---|---:|---:|:---|"]
    for name, limit, v, unit, good in rows:
        sign = "at least" if unit == "MB/s" else "at most"
        lines.append(f"| {name} | {sign} {number(limit)} {unit} | {'missing' if v is None else number(v) + ' ' + unit} | {'kept' if good else 'EXCEEDED'} |")
    return "\n".join(lines) + "\n"


def readme(folder):
    mine, other = load(folder, "myos.json"), load(folder, "linux.json")
    system = load(folder, "system.json")
    host = mine["host"]
    lines = [f"{host['cpu']}, {host['qemu'].split(' (')[0].replace(' emulator version', '')}, KVM inside WSL 2, one virtual processor, 1 GB, {mine['date'][:10]}.",
             "", "| | MyOS | Linux (Alpine, `mitigations=off`) | |", "|:---|---:|---:|:---|"]
    for title, name in README:
        a, b = mine["results"].get(name, {}), other["results"].get(name, {})
        if "samples" not in a or "samples" not in b:
            lines.append(f"| {title} | failed | | |")
            continue
        r, low, high = compare.ratio(a, b)
        said = {"slower": f"{r:.1f} times slower", "faster": f"{1 / r:.1f} times faster"}.get(compare.verdict(low, high), "equal within noise")
        lines.append(f"| {title} | {compare.show(a, host['tsc_mhz'])} | {compare.show(b, other['host']['tsc_mhz'])} | {said} |")
    m, x = system["guests"]["myos"], system["guests"]["linux"]
    a, b = statistics.median(m["boot_s"]), statistics.median(x["boot_s"])
    lines.append(f"| Start of the machine to the prompt | {a:.2f} s | {b:.2f} s | {a / b:.1f} times the time |")
    a, b = m["ram_used_at_prompt_kb"], x["ram_used_at_prompt_kb"]
    lines.append(f"| Memory in use at the prompt | {a / 1024:.0f} MB | {b / 1024:.0f} MB | {b / a:.1f} times less |")
    return "\n".join(lines) + "\n"


def changes(old_file, new_folder):
    """Every benchmark whose verdict is not "equal", the largest gain first"""
    old, new, linux = load(*os.path.split(old_file)), load(new_folder, "myos.json"), load(new_folder, "linux.json")
    rows, equal = [], []
    for name, b in new["results"].items():
        a, x = old["results"].get(name, {}), linux["results"].get(name, {})
        if "samples" not in b:
            continue
        against = f"{compare.ratio(b, x)[0]:.2f}" if "samples" in x else ""
        after = compare.show(b, new["host"]["tsc_mhz"])
        if "samples" not in a:
            rows.append((float("inf"), f"| {name} | did not finish | {after} | | {against} |"))
            continue
        r, low, high = compare.ratio(a, b)
        if compare.verdict(low, high) == "equal within noise":
            equal.append(name)
            continue
        said = f"{r:,.0f} times faster" if r >= 10 else f"{r:.1f} times faster" if r > 1 else f"**{1 / r:.2f} times slower**"
        rows.append((r, f"| {name} | {compare.show(a, old['host']['tsc_mhz'])} | {after} | {said} | {against} |"))
    lines = ["| Benchmark | Before | After | | Time of Linux = 1 |", "|:---|---:|---:|:---|---:|"] + [t for _, t in sorted(rows, key=lambda r: -r[0])]
    return "\n".join(lines) + "\n\nEqual within noise: " + (", ".join(equal) or "none") + ".\n"


def put(page, name, new):
    with open(page, encoding="utf-8") as f:
        text = f.read()
    text, n = re.subn(rf"(<!-- {name} -->\n).*?(<!-- /{name} -->)", lambda m: m[1] + new + m[2], text, flags=re.S)
    if n != 1:
        sys.exit(f"{page}: no place for {name}")
    with open(page, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--write":
        put(sys.argv[2], "budgets", table(check(sys.argv[3])))
    elif len(sys.argv) == 5 and sys.argv[1] == "--changes":
        put(sys.argv[2], "changes", changes(sys.argv[3], sys.argv[4]))
    elif len(sys.argv) == 4 and sys.argv[1] == "--readme":
        put(sys.argv[2], "performance", readme(sys.argv[3]))
    elif len(sys.argv) == 2 and not sys.argv[1].startswith("-"):
        result = check(sys.argv[1])
        print(table(result), end="")
        sys.exit(0 if all(r[4] for r in result) else 1)
    else:
        sys.exit(__doc__)
