#!/usr/bin/env python3
"""
Compare two or more results of run.py.

    compare.py BASE.json OTHER.json [MORE.json...]    the first is what is judged, the others what it is held against
    compare.py --write PAGE.md NAME BASE.json OTHER.json...    put the table between <!-- NAME --> and <!-- /NAME -->
    compare.py --gate TOLERANCES.json OLD.json NEW.json    exit status 1 if a key number got worse

The number of a benchmark is the median of its samples. The verdict comes from the interval in which the ratio
of the medians lies with 95 % (bootstrap): "faster" or "slower" only if all of it is more than 5 % away from 1.
"""

import contextlib
import io
import json
import random
import re
import statistics
import sys

NEAR = 0.05


def load(path):
    """One file, or several of the same guest as a.json,b.json: then their samples are put together"""
    first, *more = path.split(",")
    with open(first) as f:
        data = json.load(f)
    for other in more:
        for name, r in load(other)["results"].items():
            mine = data["results"].get(name)
            if mine and "samples" in mine and "samples" in r:
                mine["samples"] += r["samples"]
            else:
                data["results"][name] = r if "error" in r or not mine else mine
    return data


def lower_is_better(r):
    return r["unit"] == "cycles"


def median(r):
    return statistics.median(r["samples"])


def show(r, mhz, value=None):
    v = median(r) if value is None else value
    if r["unit"] == "cycles":
        ns = v * 1000 / mhz
        return f"{ns:.0f} ns" if ns < 10000 else f"{ns / 1000:.1f} µs" if ns < 10e6 else f"{ns / 1e6:.1f} ms"
    mb = v * mhz / 1000
    return f"{mb:.2f} MB/s" if mb < 10 else f"{mb:,.0f} MB/s"


def ratio(a, b):
    """How many times the time of b does a take (more than 1: a is slower), with its 95 % interval"""
    rng = random.Random(1)

    def one(x, y):
        return x / y if lower_is_better(a) else y / x
    sims = sorted(one(statistics.median(rng.choices(a["samples"], k=len(a["samples"]))),
                      statistics.median(rng.choices(b["samples"], k=len(b["samples"])))) for _ in range(400))
    return one(median(a), median(b)), sims[10], sims[-11]


def verdict(low, high):
    return "slower" if low > 1 + NEAR else "faster" if high < 1 / (1 + NEAR) else "equal within noise"


def tail(r):
    """p99 is the worst sample when there are 31 of them"""
    s = sorted(r["samples"])
    return s[min(len(s) - 1, int(len(s) * 0.99))] if lower_is_better(r) else s[int(len(s) * 0.01)]


def table(files):
    runs = [load(f) for f in files]
    base, others = runs[0], runs[1:]
    mhz = base["host"]["tsc_mhz"]
    print("| Benchmark | " + base["guest"] + " | worst | spread | " +
          " | ".join(f"{o['guest']} | ratio | verdict" for o in others) + " |")
    print("|:---|---:|---:|---:|" + "---:|---:|:---|" * len(others))
    count = [{} for _ in others]
    for name, r in base["results"].items():
        cells = []
        if "error" in r:
            cells = [f"failed: {r['error']}", "", ""]
        else:
            spread = statistics.pstdev(r["samples"]) / statistics.fmean(r["samples"])
            cells = [show(r, mhz), show(r, mhz, tail(r)), f"{spread:.0%}"]
        for o, c in zip(others, count):
            x = o["results"].get(name, {"error": "not run"})
            if "error" in x or "error" in r:
                cells += [show(x, o["host"]["tsc_mhz"]) if "error" not in x else "failed", "", "not comparable"]
                c["not comparable"] = c.get("not comparable", 0) + 1
                continue
            mid, low, high = ratio(r, x)
            few = min(len(r["samples"]), len(x["samples"])) < 3
            v = "too few samples" if few else verdict(low, high)
            c[v] = c.get(v, 0) + 1
            cells += [show(x, o["host"]["tsc_mhz"]), f"{mid:.2f}" if mid < 10 else f"{mid:.0f}", v]
        print(f"| {name} | " + " | ".join(cells) + " |")
    print()
    print("ratio: time of the first divided by time of the other, so 2.00 means twice as slow.")
    for o, c in zip(others, count):
        print(f"{base['guest']} against {o['guest']}: " + ", ".join(f"{n} {k}" for k, n in sorted(c.items())))


def gate(tolerances, old, new):
    limits, a, b = load(tolerances), load(old), load(new)
    bad = 0
    for name, tolerance in limits["metrics"].items():
        x, y = a["results"].get(name, {"error": "missing"}), b["results"].get(name, {"error": "missing"})
        if "error" in y:
            print(f"FAIL {name}: {y['error']}")
            bad += 1
            continue
        if "error" in x:
            print(f"new  {name}")
            continue
        mid, low, _ = ratio(y, x)
        worse = low > 1 + tolerance  # even the friendly end of the interval is beyond what is allowed
        bad += worse
        print(f"{'FAIL' if worse else 'ok  '} {name}: {mid:.2f} times the old time (allowed {1 + tolerance:.2f})")
    return bad


def write(page, name, files):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        table(files)
    with open(page, encoding="utf-8") as f:
        text = f.read()
    new, n = re.subn(rf"(<!-- {name} -->\n).*?(<!-- /{name} -->)", lambda m: m[1] + out.getvalue() + m[2], text, flags=re.S)
    if n != 1:
        sys.exit(f"{page}: no place for {name}")
    with open(page, "w", encoding="utf-8", newline="\n") as f:
        f.write(new)


if __name__ == "__main__":
    if len(sys.argv) > 5 and sys.argv[1] == "--write":
        write(sys.argv[2], sys.argv[3], sys.argv[4:])
        sys.exit(0)
    if len(sys.argv) == 5 and sys.argv[1] == "--gate":
        sys.exit(1 if gate(*sys.argv[2:]) else 0)
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    table(sys.argv[1:])
