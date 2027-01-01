#!/usr/bin/env python3
"""MyFS inside MyOS: the kernel driver and the myfs program.

    hwtest_myfs_vm.py             random operations against a model, ordinary programs, 8 power cuts
    hwtest_myfs_vm.py --kills N   only the power cuts, N of them
    hwtest_myfs_vm.py --only pages   one part: operations, programs, damage, repair, pages, memory, renames, live

A power cut is a QEMU that gets killed while operations run. Afterwards the disk must pass the check
without repair, and hold exactly what the model has after one of the operations: one that is not older
than the last sync that returned.
"""

import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from ext_model import Model, compare, random_ops, sh  # noqa: E402
from kernel_vm import SLOW, KernelVM, readable  # noqa: E402

BAD_WORDS = ("PAGE FAULT", "PANIC", "ASSERTION", "wrong checksum", "Nothing more is written", "could not be written", "WARNING: mutex 'myfs'")


def nvme(path):
    return ["-drive", f"if=none,id=n1,file={path},format=raw", "-device", "nvme,drive=n1,serial=1"]


def new_model():
    m = Model()
    m.root.children.clear()     # MyFS has no lost+found
    return m


def write_lines(path, lines):
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    return path


class Tools:
    def __init__(self, work):
        self.work, self.host = work, f"{work}/myfs"
        sh("bash", f"{HERE}/build_myfs_tool.sh", self.host)
        sh(f"{HERE}/myos-gcc", "-O2", f"{HERE}/ext_ops.c", "-o", f"{work}/ops.elf")
        sh(f"{HERE}/myos-gcc", "-O2", f"{HERE}/pagetest.c", "-o", f"{work}/pagetest.elf")

    def image(self, name, mb):
        path = f"{self.work}/{name}.img"
        sh("truncate", "-s", f"{mb}M", path)
        sh(self.host, "mkfs", path)
        return path

    def tree(self, image, sub="root"):
        out = sh(self.host, "tree", image, sub).splitlines()
        return sorted(out, key=lambda x: os.fsencode(x.split(" ")[1]).split(b"/"))

    def check(self, image):
        sh(self.host, "check", image)


def healthy(vm):
    for word in BAD_WORDS:
        if word in vm.console:
            at = vm.console.index(word)
            raise AssertionError("in the log:\n" + vm.console[max(0, at - 1000):at + 2000])


def model_tree(m):
    return sorted(m.lines(m.root, ""), key=lambda x: os.fsencode(x.split(" ")[1]).split(b"/"))


def operations(t):
    """Results of each operation and the contents afterwards, read by the driver and by the program on this machine"""
    image = t.image("ops", 100)
    files, want, m = {"/home/ops.elf": f"{t.work}/ops.elf"}, [], new_model()
    for k in range(6):
        script = random_ops(random.Random(500 + k), 500, 4096, m)
        # The model has run the script already, so a fresh one repeats all of them for the results
        files[f"/home/s{k}.in"] = write_lines(f"{t.work}/s{k}.in", script + ["tree /"])
        want.append(script + ["tree /"])
    again = new_model()
    with KernelVM(files, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e")
        for k in range(6):
            vm.check("mount /dev/nvme0n1 /mnt/e ; mount", "/mnt/e myfs rw")
            vm.run(f"/home/ops.elf /home/s{k}.in /home/s{k}.out /mnt/e", timeout=90)
            vm.check("umount /mnt/e", absent=("umount: /",))
        healthy(vm)
        vm.poweroff()
        for k in range(6):
            out = f"{t.work}/s{k}.out"
            sh("mcopy", "-o", "-i", vm.disk, f"::/home/s{k}.out", out)
            with open(out, errors="replace") as f:
                compare(f.read().splitlines(), again.expect(want[k]), f"script {k}")
    t.check(image)
    compare(t.tree(image), model_tree(m), "read on the build machine")
    return f"{sum(map(len, want))} operations"


def programs(t):
    """The myfs program in MyOS, ordinary programs on a mounted disk, a file above 4 GB, snapshots, damage"""
    image = f"{t.work}/prog.img"
    sh("truncate", "-s", "6G", image)
    with KernelVM({}, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e ; mkdir /mnt/s")
        vm.check("mount /dev/nvme0n1 /mnt/e", "unknown or damaged")
        vm.check("myfs mkfs /dev/nvme0n1", "6144 MB")
        vm.check("myfs mkfs /dev/nvme0n1", "is not empty")
        vm.check("mount /dev/nvme0n1 /mnt/e ; mount", "/dev/nvme0n1 /mnt/e myfs rw")
        vm.check("myfs check /dev/nvme0n1", "is mounted")
        vm.run("echo hello > /mnt/e/f ; /usr/bin/ln /mnt/e/f /mnt/e/hard ; /usr/bin/ln -s f /mnt/e/soft ; echo more >> /mnt/e/hard")
        vm.check("cat /mnt/e/soft", "hello", "more")
        vm.run("/usr/bin/chmod 750 /mnt/e/f")
        vm.check("/usr/bin/stat -c 'L%h-%a' /mnt/e/hard", "L2-750")
        vm.check("/usr/bin/ls --color=never -l /mnt/e", "soft -> f")
        vm.run("/usr/bin/cp /bin/echo.elf /mnt/e/prog")
        vm.check("/mnt/e/prog run from myfs", "run from myfs")
        vm.check("/usr/bin/cmp /bin/echo.elf /mnt/e/prog ; echo RC=$?", "RC=0")
        vm.check("/usr/bin/ln /mnt/e/f /home/other ; echo RC=$?", "RC=1")
        vm.run("/usr/bin/mkdir -p /mnt/e/t/u/v ; echo 1 > /mnt/e/t/u/v/w ; /usr/bin/cp -r /mnt/e/t /mnt/e/t2 ; /usr/bin/rm -r /mnt/e/t")
        vm.check("cat /mnt/e/t2/u/v/w ; /usr/bin/ls /mnt/e", "1", "t2")
        vm.check("cd /mnt/e/t2 ; umount /mnt/e ; cd /", "busy")
        # Behind 4 GB: a wrong 32-bit number anywhere would hit the start of the file
        vm.run("/usr/bin/cp /bin/echo.elf /mnt/e/big ; /usr/bin/dd if=/bin/sh.elf of=/mnt/e/big bs=1M seek=5000 conv=notrunc")
        vm.check("/usr/bin/cmp -n 4096 /bin/echo.elf /mnt/e/big ; echo RC=$?", "RC=0")
        vm.check("/usr/bin/dd if=/mnt/e/big of=/home/part bs=1M skip=5000 ; /usr/bin/cmp /home/part /bin/sh.elf ; echo RC=$?", "RC=0")
        vm.check("umount /mnt/e ; myfs check /dev/nvme0n1", "no problems", timeout=60)
        # A snapshot keeps what was there; a clone can be changed without changing the original
        vm.check("myfs snapshot /dev/nvme0n1 root before ; myfs clone /dev/nvme0n1 root work ; myfs info /dev/nvme0n1", "before", "read-only", "work")
        vm.run("mount /dev/nvme0n1 /mnt/e ; echo changed > /mnt/e/f ; /usr/bin/rm /mnt/e/prog ; umount /mnt/e")
        vm.check("mount -o subvol=before /dev/nvme0n1 /mnt/s ; cat /mnt/s/hard ; echo x > /mnt/s/new ; echo RC=$?", "more", absent=("changed", "RC=0"))
        vm.check("/usr/bin/cmp /bin/echo.elf /mnt/s/prog ; echo RC=$? ; umount /mnt/s", "RC=0")
        vm.run("mount -o subvol=work /dev/nvme0n1 /mnt/s ; echo inclone > /mnt/s/f ; umount /mnt/s")
        vm.check("mount /dev/nvme0n1 /mnt/e ; cat /mnt/e/f ; umount /mnt/e", "changed", absent=("inclone",))
        vm.check("mount -o subvol=none /dev/nvme0n1 /mnt/s", "mount: ")
        vm.check("myfs delete /dev/nvme0n1 before ; myfs delete /dev/nvme0n1 work ; myfs check /dev/nvme0n1", "no problems", timeout=60)
        healthy(vm)
        vm.poweroff()
    t.check(image)
    return "programs"


def damage(t):
    """A damaged block gives an error for that file and nothing else"""
    image = t.image("rot", 40)
    marker = b"FINDME-" * 3000
    with open(f"{t.work}/marker", "wb") as f:
        f.write(marker)
    with KernelVM({"/home/marker": f"{t.work}/marker"}, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e ; mount /dev/nvme0n1 /mnt/e ; /usr/bin/cp /home/marker /mnt/e/bad ; echo fine > /mnt/e/good ; umount /mnt/e")
        with open(image, "r+b") as f:       # the cache of the kernel is dropped with the restart below
            data = f.read()
            at = data.index(marker[:4096])  # a whole block of the file, not remains in a tree node
            f.seek(at + 100)
            f.write(bytes([data[at + 100] ^ 4]))
    with KernelVM({}, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e")
        vm.check("mount /dev/nvme0n1 /mnt/e ; /usr/bin/cat /mnt/e/bad > /dev/null ; echo RC=$?", "wrong checksum", absent=("RC=0",))
        vm.check("cat /mnt/e/good ; echo still > /mnt/e/new ; cat /mnt/e/new ; umount /mnt/e", "fine", "still")
        vm.check("myfs check /dev/nvme0n1", "is damaged", "1 problems")
        vm.check("myfs check -y /dev/nvme0n1", "1 problems are left")    # contents cannot be made again
        vm.run("mount /dev/nvme0n1 /mnt/e ; /usr/bin/rm /mnt/e/bad ; umount /mnt/e")
        vm.check("myfs check /dev/nvme0n1 ; myfs info /dev/nvme0n1", "no problems", "root")
        for word in ("PAGE FAULT", "PANIC"):
            if word in vm.console:
                raise AssertionError(vm.console[-3000:])
    return "damage"


def pages(t):
    """read, write and shared mappings see the same pages, and all of it reaches the disk"""
    image = t.image("pages", 400)
    files = {"/home/pagetest.elf": f"{t.work}/pagetest.elf"}
    with KernelVM(files, extra=nvme(image), mem="96M") as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e ; mount /dev/nvme0n1 /mnt/e")
        vm.check("/home/pagetest.elf map /mnt/e", "PAGES PASSED: map", timeout=60)
        # More than fits into memory, written and changed through a mapping
        vm.check("/home/pagetest.elf big /mnt/e 160", "PAGES PASSED: big", timeout=100)
        vm.check("/home/pagetest.elf touch /mnt/e ; /home/pagetest.elf all /mnt/e 150", "PAGES PASSED: touch", "PAGES PASSED: all", timeout=100)
        vm.check("/home/pagetest.elf wait /mnt/e", "PAGES PASSED: wait", timeout=100)
        vm.check("/home/pagetest.elf full /mnt/e", "PAGES PASSED: full", timeout=100)
        vm.check("/home/pagetest.elf attr /mnt/e", "PAGES PASSED: attr", timeout=60)
        vm.check("umount /mnt/e ; mount", "devfs /dev", absent=("/mnt/e myfs",))
        vm.check("mount /dev/nvme0n1 /mnt/e ; /home/pagetest.elf attrs /mnt/e", "PAGES PASSED: attrs")
        vm.run("mkdir /mnt/e/a ; agentctl create a --fs-read /home --fs-read /mnt/e/a --fs-write /mnt/e/a --exec /")
        vm.check("agentctl run 1 /home/pagetest.elf agent /mnt/e/a", "PAGES PASSED: agent")
        vm.check("/home/pagetest.elf after /mnt/e", "PAGES PASSED: after", timeout=60)
        # Synced through a mapping, then the power goes
        vm.check("/home/pagetest.elf sync /mnt/e", "PAGES PASSED: sync", timeout=60)
        healthy(vm)
        vm.vm.proc.kill()
        vm.vm.proc.wait()
    t.check(image)
    with KernelVM(files, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e")
        vm.check("mount /dev/nvme0n1 /mnt/e ; /home/pagetest.elf synced /mnt/e", "PAGES PASSED: synced")
        healthy(vm)
        vm.poweroff()
    return "pages"


def memory(t):
    """An agent pays for the file pages that it maps, and gets no more of them than its budget allows"""
    image = t.image("mem", 100)
    files = {"/home/pagetest.elf": f"{t.work}/pagetest.elf"}
    with KernelVM(files, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e ; mount /dev/nvme0n1 /mnt/e")
        vm.check("/home/pagetest.elf big /mnt/e 40", "PAGES PASSED: big", timeout=60)
        vm.run("agentctl create small --fs-read / --fs-write /mnt/e --exec / --mem 8192 --procs 4")
        vm.check("agentctl run 1 /home/pagetest.elf touch /mnt/e", "BUDGET EXCEEDED: mem pages", absent=("PAGES PASSED",), timeout=60)
        # What it had is given back
        vm.run("agentctl create large --fs-read / --fs-write /mnt/e --exec / --mem 12000 --procs 4")
        vm.check("agentctl run 2 /home/pagetest.elf touch /mnt/e ; agentctl run 2 /home/pagetest.elf touch /mnt/e ; echo 'E'ND", "PAGES PASSED: touch", "END", timeout=60)
        # The agent pays, another program has the same pages, the agent is killed: nobody pays, and its place is free again
        vm.run("agentctl create third --fs-read / --exec / --mem 12000 --procs 4 ; agentctl run 3 /home/pagetest.elf hold /mnt/e &")
        vm.run("sleep 2 ; /home/pagetest.elf hold /mnt/e &")
        vm.check("sleep 2 ; agentctl status 3 ; agentctl kill 3 ; sleep 1", "Killed")
        out = vm.run("agentctl status 3")
        if not re.search(r"MemPages:\s+0\b", out) or vm.console.count("PAGES HELD") != 2:
            raise AssertionError("after the end of the agent:\n" + readable(out))
        healthy(vm)
        vm.poweroff()
    return "memory"


def renames(t):
    """Files that are written, closed and renamed, without a sync: after a power cut each is whole or not there.
    So many that the core commits by itself, not only every 5 seconds."""
    def one(seed):
        image = t.image(f"ren{seed}", 200)
        with KernelVM({"/home/pagetest.elf": f"{t.work}/pagetest.elf"}, extra=nvme(image), mem="40M") as vm:
            vm.run("mkdir /mnt ; mkdir /mnt/e ; mount /dev/nvme0n1 /mnt/e")
            vm.vm.send_line("/home/pagetest.elf storm /mnt/e")
            if vm.vm.wait_for(f"STORM {5000 + 1500 * seed}", timeout=60 * SLOW) is None:
                raise AssertionError("no storm:\n" + vm.console[-1500:])
            time.sleep(0.1 * seed)
            vm.vm.proc.kill()
            vm.vm.proc.wait()
            healthy(vm)
        t.check(image)
        files = [x for x in t.tree(image) if x.split(" ")[1].startswith("/f")]
        bad = [x for x in files if x.split(" ", 4)[4] not in whole]
        if bad or len(files) < 100:
            raise AssertionError(f"{len(bad)} of {len(files)} files are not whole: {bad[:3]}")
        return len(files)
    whole = {f"6000 {zlib.crc32(bytes([65 + k]) * 6000):08x}" for k in range(26)}
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        return f"renames: {list(pool.map(one, range(1, 7)))} files, all whole"


def live(t):
    """Scrub, snapshots and discard on a mounted disk that programs write to"""
    image = t.image("live", 300)
    marker = b"FINDME+" * 3000
    with open(f"{t.work}/marker", "wb") as f:
        f.write(marker)
    drive = ["-drive", f"if=none,id=n1,file={image},format=raw,discard=unmap,detect-zeroes=off", "-device", "nvme,drive=n1,serial=1"]
    files = {"/home/pagetest.elf": f"{t.work}/pagetest.elf", "/home/marker": f"{t.work}/marker"}
    with KernelVM(files, extra=drive, mem="96M") as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e ; mkdir /mnt/s ; mount /dev/nvme0n1 /mnt/e")
        vm.check("/home/pagetest.elf big /mnt/e 60 ; cp /home/marker /mnt/e/bad ; sync", "PAGES PASSED", timeout=60)
        # The copy has what was written until then, also what no commit has written yet
        vm.check("echo one > /mnt/e/f ; myfs snapshot /mnt/e root before ; echo two > /mnt/e/f ; myfs clone /mnt/e before work ; myfs info /mnt/e",
                 "before", "read-only", "work", "damaged blocks found 0")
        vm.check("myfs snapshot /mnt/e root before ; echo RC=$?", "RC=1")
        vm.check("myfs delete /mnt/e root ; echo RC=$?", "busy", "RC=1")
        vm.check("myfs snapshot /home root x ; echo RC=$?", "is not on a mounted MyFS", "RC=1")
        # While others write
        vm.check("/home/pagetest.elf big /mnt/e 50 & myfs scrub /mnt/e ; myfs scrub /mnt/e ; wait ; echo 'D'ONE", " 0 damaged", "DONE", timeout=90)
        vm.check("agentctl create a --fs-read / --exec / ; agentctl run 1 /bin/myfs scrub /mnt/e", "Not owner", absent=("blocks read",))
        full = os.stat(image).st_blocks * 512 >> 20
        vm.check("rm /mnt/e/big ; myfs delete /mnt/e before ; sleep 2 ; myfs delete /mnt/e work ; sleep 3 ; sync ; sync ; sync ; myfs trim /mnt/e", "MB are given back", timeout=60)
        left = os.stat(image).st_blocks * 512 >> 20
        if left > 20 or full < 60:
            raise AssertionError(f"discard: {full} MB were in use on the host, and {left} MB still are")
        with open(image, "r+b") as f:
            data = f.read()
            f.seek(data.index(marker[:4096]) + 5)
            f.write(b"X")
        vm.check("myfs scrub /mnt/e ; echo RC=$? ; myfs info /mnt/e", "in the contents of inode", ", 1 damaged", "RC=1", "damaged blocks found 1", absent=("before", "work"))
        vm.check("cat /mnt/e/f ; rm /mnt/e/bad ; umount /mnt/e ; myfs check /dev/nvme0n1", "two", "no problems")
        for word in ("PAGE FAULT", "PANIC", "WARNING: mutex 'myfs'"):
            if word in vm.console:
                raise AssertionError(vm.console[-3000:])
        vm.poweroff()
    t.check(image)
    return f"live: {full} MB on the host, {left} MB after the discard"


def repair(t):
    """All of the reference table is damaged: the program makes it again, and the files are all there"""
    image, m = t.image("fix", 40), new_model()
    script = random_ops(random.Random(77), 300, 4096, m, max_file=60000)
    files = {"/home/ops.elf": f"{t.work}/ops.elf", "/home/s.in": write_lines(f"{t.work}/fix.in", script)}
    with KernelVM(files, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e ; mount /dev/nvme0n1 /mnt/e ; /home/ops.elf /home/s.in /dev/null /mnt/e ; umount /mnt/e", timeout=60)
        vm.poweroff()
    hit = 0
    with open(image, "r+b") as f:
        data = f.read()
        for at in range(0, len(data), 4096):
            if data[at:at + 4] in (b"MYFR", b"MYFI"):
                f.seek(at + 2000)
                f.write(b"damage")
                hit += 1
    assert hit > 1
    with KernelVM({}, extra=nvme(image)) as vm:
        vm.run("mkdir /mnt ; mkdir /mnt/e")
        vm.check("mount /dev/nvme0n1 /mnt/e", "mount: ")
        vm.check("myfs check -y /dev/nvme0n1", "cannot be read", ": repaired")
        vm.check("mount /dev/nvme0n1 /mnt/e ; echo new > /mnt/e/after ; cat /mnt/e/after ; /usr/bin/rm /mnt/e/after ; umount /mnt/e", "new")
        vm.poweroff()
    t.check(image)
    compare(t.tree(image), model_tree(m), "after the repair")
    return "repair"


def power_cut(t, seed):
    rng = random.Random(seed)
    image, parts, m = t.image(f"cut{seed}", 48), [], new_model()
    files = {"/home/ops.elf": f"{t.work}/ops.elf"}
    for k in range(12):
        script = random_ops(rng, 150, 4096, m, max_file=60000)
        for at in range(len(script) - rng.randrange(1, 9), 0, -rng.randrange(4, 12)):
            script.insert(at, "sync")
        parts.append(script + ["sync"])
        files[f"/home/p{k}"] = write_lines(f"{t.work}/cut{seed}-{k}", parts[-1])
    command = " ; ".join(f"/home/ops.elf /home/p{k} /dev/null /mnt/e ; echo 'P'ART-{k}-" for k in range(12))
    with KernelVM(files, extra=nvme(image)) as vm:
        vm.check("mkdir /mnt ; mkdir /mnt/e ; mount /dev/nvme0n1 /mnt/e ; mount", "/mnt/e myfs rw")
        vm.vm.send_line(command)
        # At a random moment of a random part, so that a fast machine is not finished before the cut
        part = rng.randrange(0, 11)
        if part and vm.vm.wait_for(f"PART-{part - 1}-", timeout=60 * SLOW) is None:
            raise AssertionError("the operations take too long:\n" + vm.console[-1500:])
        time.sleep(rng.random() * (1.0 if part == 0 else 0.25) * SLOW)
        vm.vm.proc.kill()
        vm.vm.proc.wait()
        vm.vm.drain(0.2)    # what it had already printed
        healthy(vm)
        done = [int(x) for x in re.findall(r"PART-(\d+)-", vm.console)]
    first = max(done) + 1 if done else 0    # these parts were synced
    t.check(image)
    found, m, steps = t.tree(image), new_model(), 0
    for part in parts[:first]:
        for line in part:
            m.run(line)
    if model_tree(m) != found:
        for line in (x for part in parts[first:] for x in part):
            m.run(line)
            steps += 1
            if line != "sync" and not line.startswith("holdread") and model_tree(m) == found:
                break
        else:
            raise AssertionError(f"power cut {seed}: the disk has a state that never was, after part {first - 1}: {found[:20]}")
    os.unlink(image)
    return first, steps


def main():
    kills = int(sys.argv[sys.argv.index("--kills") + 1]) if "--kills" in sys.argv else 0
    parts = (operations, programs, damage, repair, pages, memory, renames, live)
    if "--only" in sys.argv:
        name = sys.argv[sys.argv.index("--only") + 1]
        with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
            try:
                print("passed:", {f.__name__: f for f in parts}[name](Tools(work)))
            except AssertionError as e:
                print(f"FAILED: {e}")
                return 1
        return 0
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        t = Tools(work)
        with concurrent.futures.ThreadPoolExecutor(6 if kills else 2) as pool:
            jobs = [] if kills else [pool.submit(f, t) for f in parts]
            cuts = [pool.submit(power_cut, t, s) for s in range(1, (kills or 8) + 1)]
            bad = 0
            for j in jobs + cuts:
                try:
                    r = j.result()
                    if j in jobs:
                        print("passed:", r, flush=True)
                except (AssertionError, OSError, ValueError, subprocess.SubprocessError) as e:
                    bad += 1
                    print(f"FAILED: {type(e).__name__}: {e}", flush=True)
        where = [j.result() for j in cuts if not j.exception()]
    busy = sum(1 for first, _ in where if first < 12)
    print(f"{len(where)} of {len(cuts)} power cuts passed, {busy} of them while operations ran; synced parts: {sorted(f for f, _ in where)}")
    if busy * 2 < len(cuts):
        print("FAILED: too few power cuts hit running operations")
        bad += 1
    if bad:
        return 1
    print("ALL MYFS VM TESTS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
