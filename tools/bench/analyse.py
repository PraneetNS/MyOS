#!/usr/bin/env python3
"""
Where does the time of a benchmark go? Runs each one under `prof` and under `trace` in MyOS.

    analyse.py --out DIR [--iso myos.iso] [--kernel isodir/boot/myos.bin] NAME...

For whole kernel stacks use a kernel made with `make PROFILE=1`. For each NAME it writes NAME.svg (a flame graph),
NAME.txt (functions with most samples, then what the trace says about waiting, system calls and the disk).
"""

import argparse
import contextlib
import io
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, ".."))
import flamegraph  # noqa: E402
import run as bench  # noqa: E402
import trace_view  # noqa: E402
from myos import Machine  # noqa: E402

ROOT = bench.ROOT


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("names", nargs="+")
    ap.add_argument("--out", required=True)
    ap.add_argument("--iso", default="myos.iso")
    ap.add_argument("--kernel", default=os.path.join(ROOT, "isodir/boot/myos.bin"))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    kernel = flamegraph.Symbols(a.kernel)
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        exe = os.path.join(work, "bench")
        bench.sh("musl-gcc", "-static", "-O2", "-fno-omit-frame-pointer", "-idirafter", "/usr/include", "-idirafter", "/usr/include/x86_64-linux-gnu",
                 os.path.join(HERE, "bench.c"), "-o", exe)
        m = Machine(work, "myos", None, {"/home/bench": exe}, iso=a.iso)
        m.ready()
        for n in a.names:
            run = f"/home/bench /dev/null /home /dev/shm {n}"
            m.ask(f"prof -F 4000 -k 16384 -o /home/p-{n} {run}", timeout=100)
            m.ask(f"trace -k 16384 -o /home/t-{n} {run}", timeout=100)
            print("ran", n, flush=True)
        m.stop()
        for n in a.names:
            for k in "pt":
                bench.sh("mcopy", "-o", "-i", m.disk, f"::/home/{k}-{n}", work)
            head, samples = flamegraph.load(f"{work}/p-{n}", kernel, [("bench", flamegraph.Symbols(exe))])
            with open(f"{a.out}/{n}.svg", "w") as f:
                f.write(flamegraph.svg(samples, f"{n}: {len(samples)} samples of all processes (blue: kernel)"))
            text = io.StringIO()
            with contextlib.redirect_stdout(text):
                print(f"{n}\n\nProfile: {len(samples)} samples of all processes; {' '.join(head[1:])}\n\n{flamegraph.top(samples, 14)}\n\nTrace: ", end="")
                trace_view.summary(trace_view.Trace(f"{work}/t-{n}"))
            with open(f"{a.out}/{n}.txt", "w") as f:
                f.write(text.getvalue())
    subprocess.run(["ls", a.out], check=False)


if __name__ == "__main__":
    main()
