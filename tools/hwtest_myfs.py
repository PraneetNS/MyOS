#!/usr/bin/env python3
"""The core of MyFS on the build machine (myfstest.cpp): power cuts, random operations against a model,
damaged blocks, a full disk. Five bugs that are put in on purpose must be found.

    hwtest_myfs.py          a part of it, for each test run
    hwtest_myfs.py --full   at least 20,000 power cuts and 500,000 changes; takes a few minutes
    hwtest_myfs.py --bugs   only the five bugs
"""

import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
WORKLOADS = ("create", "write", "rename", "unlink", "truncate", "link", "symlink", "mkdir", "snapshot", "attr", "mixed",
             "mixed:full", "write:full", "create:full")
# number in MYFS_BUG, what is wrong, the test that has to notice it, what it has to say
BUGS = (
    (1, "checksums are not compared", ("rot", "1"), r"damage in block \d+ was not found"),
    (2, "no flush before the superblock", ("crash", "11", "600", "300", "write"), r"wrong checksum|problems write seed|instead of 0"),
    (4, "blocks are overwritten in place", ("crash", "11", "600", "300", "write"), r"problems write seed .* after flush"),
    (8, "freed blocks are used again at once", ("crash", "11", "600", "300", "write"), r"mf_commit|problems write seed|wrong checksum"),
    (16, "discard forgets the states on the disk", ("crash", "11", "600", "300", "write"), r"problems after a rollback|problems write seed"),
)


def run(tool, args, bug=0):
    env = dict(os.environ, MYFS_BUG=str(bug))
    p = subprocess.run([tool, *args], capture_output=True, text=True, env=env, timeout=900)
    return p.returncode, p.stdout + p.stderr


def main():
    full, only_bugs = "--full" in sys.argv, "--bugs" in sys.argv
    os.nice(19)     # other sessions run at the same time, and some of them measure how long something takes
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        checked, fast = f"{work}/checked", f"{work}/fast"
        for out, kind in ((checked, []), (fast, ["fast"])):
            subprocess.run(["bash", f"{HERE}/build_myfstest.sh", out, *kind], check=True)
        jobs = []
        if not only_bugs:
            for w in WORKLOADS:
                # `checked` looks for memory errors and is ten times slower
                jobs.append((checked if full or w == "mixed" else fast, ("crash", "21", "400", "150", w)))
                for seed in range(31, 34) if full else ():
                    jobs.append((fast, ("crash", str(seed), "600", "1500", w)))
            for seed in range(1, 9) if full else (1, 2):
                jobs.append((fast, ("model", str(seed), "62500" if full else "10000", ("200", "48", "96", "16")[seed % 4])))
            jobs.append((checked, ("model", "99", "15000" if full else "3000", "48")))
            for seed in ("1", "2", "3") if full else ("1",):
                jobs += [(checked, ("rot", seed)), (checked, ("space", seed)), (checked, ("repair", seed))]
        bad = 0
        states = changes = 0
        with concurrent.futures.ThreadPoolExecutor(max(2, min(8, (os.cpu_count() or 2) // 2)) if full else 2) as pool:
            normal = [(args, pool.submit(run, tool, args)) for tool, args in jobs]
            mutants = [(b, pool.submit(run, checked, b[2], b[0])) for b in BUGS]
            for args, job in normal:
                rc, out = job.result()
                print(out.strip()[-1500:] if rc else out.strip().splitlines()[-1])
                bad += rc != 0
                if rc:
                    print("FAILED:", *args)
                m = re.search(r"(\d+) states checked", out)
                states += int(m[1]) if m else 0
                m = re.search(r"(\d+) changes", out)
                changes += int(m[1]) if m else 0
            for (_, what, args, says), job in mutants:
                rc, out = job.result()
                caught = rc == 1 and re.search(says, out)
                print(f"bug on purpose: {what}: " + (f"caught by `{args[0]}`: {caught[0]}" if caught else f"NOT CAUGHT (rc {rc})\n" + out[-1500:]))
                bad += not caught
        if bad:
            print(f"MYFS TESTS FAILED: {bad}")
            return 1
        if not only_bugs:
            print(f"{states} power cuts, {changes} changes compared with the model")
            if states < (20000 if full else 2000):
                print("MYFS TESTS FAILED: too few power cuts")
                return 1
        print("MYFS_BUGS_ALL_CAUGHT" if only_bugs else "ALL MYFS TESTS PASSED")
        return 0


if __name__ == "__main__":
    sys.exit(main())
