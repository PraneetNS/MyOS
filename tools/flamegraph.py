#!/usr/bin/env python3
"""
A picture or a list from what `prof` recorded in MyOS.

    flamegraph.py PROF.txt [--kernel isodir/boot/myos.bin] [--user NAME=PROGRAM.elf]... [--only NAME] [-o OUT.svg] [--top N]

--user gives the symbols of a program; NAME is the beginning of its process name. Stripped files have none.
--only keeps the samples of processes whose name begins like that. --top prints the functions with most samples.
"""

import argparse
import bisect
import collections
import html
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


class Symbols:
    def __init__(self, path):
        text = subprocess.run(["nm", "-n", path], capture_output=True, text=True, check=True).stdout
        found = [(int(a, 16), n) for a, n in re.findall(r"^([0-9a-f]+) [tTwW] (\S+)$", text, re.M)]
        self.at, self.name = [a for a, _ in found], [n for _, n in found]

    def find(self, address):
        i = bisect.bisect_right(self.at, address) - 1
        return self.name[i] if i >= 0 and address - self.at[i] < 0x20000 else None


def load(path, kernel, users, only=None):
    """[(process, [outermost ... innermost function])]"""
    with open(path) as f:
        head = f.readline()
        if not head.startswith("PROFILE"):
            sys.exit(path + " is not from prof")
        out = []
        for line in f:
            f1 = line.split()
            if len(f1) < 5:
                continue
            nk, name, ips = int(f1[2]), f1[4], [int(x, 16) for x in f1[5:]]
            if only and not name.startswith(only):
                continue
            table = next((s for n, s in users if name.startswith(n)), None)
            stack = []
            for i, ip in enumerate(ips):
                # A return address is behind the call, which can be the start of the next function
                if i < nk:
                    stack.append((kernel.find(ip - (i > 0)) or hex(ip)) + "_[k]")
                else:
                    stack.append((table and table.find(ip - (i > nk))) or "[" + name.split("-fork")[0] + "]")
            out.append((name.split("-fork")[0], stack[::-1]))
    return head.split(), out


def top(samples, count):
    own, all_ = collections.Counter(), collections.Counter()
    for _, stack in samples:
        if stack:
            own[stack[-1]] += 1
            all_.update(set(stack))
    lines = [f"{'own':>7} {'with callees':>13}  function"]
    n = len(samples) or 1
    lines += [f"{c / n:7.1%} {all_[f] / n:13.1%}  {f}" for f, c in own.most_common(count)]
    return "\n".join(lines)


def svg(samples, title):
    root = {"n": 0, "c": {}}
    for name, stack in samples:
        at = root
        at["n"] += 1
        for f in [name] + stack:
            at = at["c"].setdefault(f, {"n": 0, "c": {}})
            at["n"] += 1
    total, width, row = root["n"] or 1, 1200, 17
    boxes, deepest = [], 0

    def walk(node, name, x, depth):
        nonlocal deepest
        w = node["n"] / total * width
        if w < 0.4:
            return
        deepest = max(deepest, depth)
        boxes.append((x, w, depth, name, node["n"]))
        for f, child in sorted(node["c"].items()):
            walk(child, f, x, depth + 1)
            x += child["n"] / total * width
    walk(root, "all", 0, 0)
    height = (deepest + 1) * row + 50
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{width + 20}" height="{height}" font-family="monospace" font-size="11">',
           f'<rect width="100%" height="100%" fill="#fffdf6"/><text x="10" y="20" font-size="14">{html.escape(title)}</text>']
    for x, w, depth, name, n in boxes:
        y = height - (depth + 1) * row - 8
        seed = sum(map(ord, name))
        color = f"hsl({200 + seed % 25},55%,{68 + seed % 12}%)" if name.endswith("_[k]") else f"hsl({25 + seed % 25},80%,{66 + seed % 12}%)"
        label = name.replace("_[k]", "")
        text = html.escape(label if len(label) * 6.7 < w - 4 else label[:max(0, int((w - 10) / 6.7))] + ".." if w > 28 else "")
        out.append(f'<g><title>{html.escape(name)}: {n} samples, {n / total:.1%}</title><rect x="{x + 10:.1f}" y="{y}" width="{max(w - 0.5, 0.3):.1f}" '
                   f'height="{row - 1}" fill="{color}"/><text x="{x + 13:.1f}" y="{y + 12}">{text}</text></g>')
    return "\n".join(out) + "\n</svg>\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--kernel", default=os.path.join(HERE, "..", "isodir/boot/myos.bin"))
    ap.add_argument("--user", action="append", default=[])
    ap.add_argument("--only")
    ap.add_argument("-o", "--out")
    ap.add_argument("--top", type=int, default=0)
    a = ap.parse_args()
    users = [(u.split("=", 1)[0], Symbols(u.split("=", 1)[1])) for u in a.user]
    head, samples = load(a.file, Symbols(a.kernel), users, a.only)
    print(f"{len(samples)} samples; {' '.join(head[1:])}")
    if a.top or not a.out:
        print(top(samples, a.top or 20))
    if a.out:
        with open(a.out, "w") as f:
            f.write(svg(samples, f"{os.path.basename(a.file)}: {len(samples)} samples (blue: kernel)"))


if __name__ == "__main__":
    main()
