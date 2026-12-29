#!/usr/bin/env python3
"""
ext2, ext3 and ext4 against e2fsprogs, in both directions.

Part 1 runs the driver on this machine (ext_ops.c with ext_host.h): random operations, power
cuts, failing disks and damaged images, with the address sanitizer.
Part 2 does the same kinds of work inside MyOS, on image files behind loop devices.
A model (ext_model.py) says what each operation must return. e2fsck must find nothing to repair.

EXT_ROUNDS=10 multiplies the work of part 1.
"""

import errno
import glob
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import zlib
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from ext_model import (DAMAGE_OPS, Model, compare, damage, debugfs_lines, fsck, host_model, mkfs,  # noqa: E402
                       pattern, random_ops, sample_tree, sh, without_links)
from kernel_vm import KernelVM  # noqa: E402

ROUNDS = int(os.environ.get("EXT_ROUNDS", "1"))

EXT2 = {
    "e1k": (["-t", "ext2", "-b", "1024", "-I", "128"], 10000, 1024),
    "e4k": (["-t", "ext2", "-b", "4096", "-I", "256", "-g", "1024"], 14000, 4096),
    "e2k": (["-t", "ext2", "-b", "2048", "-I", "256", "-g", "2048", "-O", "meta_bg,^resize_inode,^filetype,^dir_index"], 12000, 2048),
    "rev0": (["-t", "ext2", "-b", "1024", "-E", "revision=0"], 9000, 1024),
}
READ_ONLY = {
    "ext4": ["-t", "ext4"],
    "ext4k1": ["-t", "ext4", "-b", "1024"],
    "ext4gdt": ["-t", "ext4", "-b", "2048", "-O", "^metadata_csum,uninit_bg"],
    "ext3": ["-t", "ext3"],
}


def write_lines(path, lines):
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def read_lines(path):
    with open(path, errors="replace") as f:
        return f.read().splitlines()


def expect_sample(top, script=("tree /",)):
    return host_model(top).expect(script)


# ---- part 1: on this machine ---------------------------------------------------


def host_ops(work, image, script, *args, status=(0,), env=None):
    write_lines(image + ".in", script)
    r = subprocess.run([os.path.join(work, "ops"), image, image + ".in", image + ".out", *args], timeout=120,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env={**os.environ, **(env or {})})
    log = r.stdout.decode(errors="replace")
    if r.returncode not in status:
        raise AssertionError(f"{image}: exit status {r.returncode}\n{log[-4000:]}")
    return read_lines(image + ".out") if r.returncode == 0 else None, log


def judge_crash(image):
    """After a power cut e2fsck may find leaks and wrong counters, but nothing that loses or mixes data"""
    text = sh("e2fsck", "-fn", image, ok=None)
    unnamed = set(re.findall(r"nattached (?:zero-length )?inode (\d+)", text))
    for line in text.splitlines():
        bad = re.search(r"ultiply-claimed|deleted/unused|unused inode|uplicate|invalid inode|llegal|corrupt|bad ", line)
        if "differences:" in line:  # "+" is something in use that the bitmap calls free
            for a, b in re.findall(r"\+\(?(\d+)(?:--(\d+))?", line):
                bad = bad or any(line.startswith("Block") or str(n) not in unnamed for n in range(int(a), int(b or a) + 1))
        if bad:
            raise AssertionError(f"{image} after a power cut: {line}")


def host_random(work, name, seed):
    options, kb, bs = EXT2[name]
    image = mkfs(os.path.join(work, f"{name}-{seed}.img"), kb, *options)
    script = random_ops(random.Random(seed), 600, bs, Model()) + ["tree /"]
    want = Model().expect(script)
    got, _ = host_ops(work, image, script)
    compare(got, want, f"{name}, seed {seed}")
    fsck(image)
    dump = tempfile.mkdtemp(dir=work)
    compare(debugfs_lines(image, dump), without_links(want), f"{name}, seed {seed}, read by debugfs")


def host_crash(work, name, seed):
    options, _, bs = EXT2[name]
    image = mkfs(os.path.join(work, f"crash-{name}-{seed}.img"), 5000, *options)
    states = tempfile.mkdtemp(dir=work)
    host_ops(work, image, random_ops(random.Random(seed), 150, bs, Model(), 60000), "rw", str(seed), states)
    files = sorted(glob.glob(states + "/*"))
    if len(files) < 20:
        raise AssertionError("too few crash states")
    for f in files:
        judge_crash(f)
    # The disk must also stay sound if nobody runs e2fsck
    _, log = host_ops(work, files[len(files) // 2], ["mkdir /zz 0755", "fill /zz 9000", "unlink /zz/f1", "tree /"])
    if "damaged" in log:
        raise AssertionError(log)
    judge_crash(files[len(files) // 2])
    shutil.rmtree(states)


def host_damage(work, bases, seed):
    rng = random.Random(seed)
    data = bytearray(bases[seed % len(bases)])
    damage(data, rng, rng.choice([1, 1, 2, 5, 20]))
    image = os.path.join(work, f"damage{seed}.img")
    with open(image, "wb") as f:
        f.write(data)
    # 3: refused to mount. Every fourth disk also fails some writes.
    host_ops(work, image, DAMAGE_OPS, status=(0, 3), env={"EXT_FAIL_EVERY": "50"} if seed % 4 == 0 else None)
    for f in glob.glob(image + "*"):
        os.unlink(f)


def host_large(work):
    """Offsets have 32 bits: the last byte below 4 GB can be written, larger files are refused, not cut"""
    low, high = 0x80000000, 0xFFFFFFFF
    script = ["create /a 0644", f"write /a {low + 5} 100 7", f"write /a {high - 300} 5000 8", f"write /a {high} 1 1", "append /a 1 1",
              "hold 0 /a", f"holdread 0 {low} 300", f"holdread 0 {high - 400} 1000", "drop 0", "trunc /a 3000000000", "create /b 0644",
              f"trunc /b {high}", "trunc /b 10"]
    for name, bs in (("e1k", 1024), ("e4k", 4096)):
        image = mkfs(os.path.join(work, f"large{bs}.img"), 5000, *EXT2[name][0])
        got, _ = host_ops(work, image, script)
        part = bytes(5) + pattern(low + 5, 100, 7) + bytes(195)
        end = bytes(100) + pattern(high - 300, 300, 8)
        want = ["1 0", "2 100", "3 300", f"4 {-errno.EFBIG}", f"5 {-errno.EFBIG}", "6 0", f"H {zlib.crc32(part):08x}", "7 300",
                f"H {zlib.crc32(end):08x}", "8 400", "9 0", "10 0", "11 0", "12 0", "13 0"]
        compare(got, want, "large file")
        fsck(image)
        # A file of 5 GB made elsewhere: visible, but neither readable nor changed
        sh("debugfs", "-w", "-R", "sif /b size 5000000000", image)
        got, _ = host_ops(work, image, ["hold 0 /b", "holdread 0 0 10", "holdwrite 0 0 10 1", "drop 0", "append /b 1 1", "trunc /b 0"])
        no = -errno.EFBIG
        compare(got, ["1 0", "H 00000000", f"2 {no}", f"3 {no}", "4 0", f"5 {no}", f"6 {no}"], "file above 4 GB")
        if "Size: 5000000000" not in sh("debugfs", "-R", "stat /b", image):
            raise AssertionError("the size of the large file changed")


def host_unwritten(work):
    """Allocated but never written extents read as zeros, whatever the disk has there"""
    image = mkfs(os.path.join(work, "unwritten.img"), 5000, "-t", "ext4", "-b", "1024")
    with open(image, "r+b") as f:
        f.seek(4000 * 1024)
        f.write(b"\xEE" * 1000 * 1024)
    empty = os.path.join(work, "empty")
    open(empty, "w").close()
    sh("debugfs", "-w", "-R", f"write {empty} f", image)
    sh("debugfs", "-w", "-R", "fallocate f 0 2999", image)
    sh("debugfs", "-w", "-R", "sif f size 3000000", image)
    if "Uninit" not in sh("debugfs", "-R", "ex f", image):
        raise AssertionError("the image has no unwritten extent")
    got, _ = host_ops(work, image, ["tree /"])
    if not any(x.startswith("T /f ") and x.endswith(f" 3000000 {zlib.crc32(bytes(3000000)):08x}") for x in got):
        raise AssertionError(got)


def on_host(work, bases):
    sh("gcc", "-g", "-O1", "-std=gnu11", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-strict-aliasing",
       "-DEXT_HOST", "-I", os.path.join(HERE, "../src"), "-o", os.path.join(work, "ops"), os.path.join(HERE, "ext_ops.c"))
    with ThreadPoolExecutor(4) as pool:
        jobs = [pool.submit(host_large, work), pool.submit(host_unwritten, work)]
        jobs += [pool.submit(host_random, work, n, s) for n in EXT2 for s in range(2 * ROUNDS)]
        jobs += [pool.submit(host_crash, work, n, s) for n in EXT2 for s in range(ROUNDS)]
        jobs += [pool.submit(host_damage, work, bases, s) for s in range(100 * ROUNDS)]
        for j in jobs:
            j.result()


# ---- part 2: in MyOS -----------------------------------------------------------


class Guest:
    def __init__(self, vm, work):
        self.vm, self.work, self.outputs = vm, work, []

    def ops(self, image, script_name, options=""):
        """Mount, run a script, unmount. Its output is fetched after shutdown."""
        out = f"/home/{script_name}.out"
        self.vm.check(f"mount {options} /home/{image}.img /mnt/e", absent=("mount: /",))
        self.vm.run(f"/home/ops.elf /home/{script_name}.in {out} /mnt/e", timeout=60)
        self.vm.check("umount /mnt/e", absent=("umount: /",))
        self.outputs.append(script_name)

    def fetch(self, name):
        path = os.path.join(self.work, "guest-" + name)
        sh("mcopy", "-o", "-i", self.vm.disk, "::/home/" + name, path)
        return path


def shell_commands(vm):
    """Ordinary programs on a mounted ext2: links, permissions, programs, moves between disks, denied agents"""
    vm.check("mount /home/cmds.img /mnt/e ; mount", "/home/cmds.img /mnt/e ext2 rw")
    vm.check("cat /proc/filesystems", "ext2", "ext3", "ext4")
    vm.run("echo hello > /mnt/e/f ; /usr/bin/ln /mnt/e/f /mnt/e/hard ; /usr/bin/ln -s f /mnt/e/soft")
    vm.run("echo more >> /mnt/e/hard")
    vm.check("cat /mnt/e/soft", "hello", "more")
    vm.check("/usr/bin/stat -c 'L%h-%a' /mnt/e/f", "L2-644")
    vm.run("/usr/bin/chmod 750 /mnt/e/f")
    vm.check("/usr/bin/stat -c 'L%h-%a' /mnt/e/hard", "L2-750")
    vm.check("/usr/bin/ls --color=never -l /mnt/e", "soft -> f")
    vm.run("/usr/bin/cp /bin/echo.elf /mnt/e/prog")
    vm.check("/mnt/e/prog run from ext2", "run from ext2")
    vm.check("/usr/bin/cmp /bin/echo.elf /mnt/e/prog ; echo RC=$?", "RC=0")
    vm.run("/usr/bin/mv /mnt/e/prog /home/moved ; /usr/bin/mv /home/moved /mnt/e/back")
    vm.check("/usr/bin/cmp /bin/echo.elf /mnt/e/back ; echo RC=$?", "RC=0")
    vm.check("/usr/bin/ln /mnt/e/f /home/other ; echo RC=$?", "RC=1")
    vm.run("/usr/bin/mkdir -p /mnt/e/t/u/v ; echo 1 > /mnt/e/t/u/v/w ; /usr/bin/cp -r /mnt/e/t /mnt/e/t2 ; /usr/bin/rm -r /mnt/e/t")
    vm.check("cat /mnt/e/t2/u/v/w ; /usr/bin/ls /mnt/e", "1", "t2")
    # An agent that may only read must not get a second, writable name, nor change permissions
    vm.run("mkdir /mnt/e/open ; agentctl create x --fs-read / --fs-write /mnt/e/open --exec /usr/bin --exec /bin")
    vm.run("agentctl run 1 /usr/bin/ln /mnt/e/f /mnt/e/open/f ; agentctl run 1 /usr/bin/chmod 777 /mnt/e/f")
    vm.run("agentctl run 1 /usr/bin/touch /mnt/e/open/ok")
    vm.check("/usr/bin/ls /mnt/e/open ; /usr/bin/stat -c 'L%h-%a' /mnt/e/f", "ok", "L2-750")
    vm.check("cd /mnt/e/t2 ; umount /mnt/e ; cd /", "busy")
    vm.check("umount /mnt/e ; mount", absent=("ext2",))


def in_vm(work, bases):
    sample = os.path.join(work, "sample")
    files, scripts, want = {}, {}, {}

    def add_script(name, script, result):
        write_lines(os.path.join(work, name + ".in"), script)
        files[f"/home/{name}.in"] = os.path.join(work, name + ".in")
        scripts[name], want[name] = script, result

    def add_image(name, *args, **kw):
        files[f"/home/{name}.img"] = mkfs(os.path.join(work, f"vm-{name}.img"), *args, **kw)
        return files[f"/home/{name}.img"]

    sh(os.path.join(HERE, "myos-gcc"), "-O2", os.path.join(HERE, "ext_ops.c"), "-o", os.path.join(work, "ops.elf"))
    files["/home/ops.elf"] = os.path.join(work, "ops.elf")
    for name, (options, kb, bs) in EXT2.items():
        add_image(name, kb, *options)
        script = random_ops(random.Random(1000 + bs), 250, bs, Model()) + ["tree /"]
        add_script(name, script, Model().expect(script))
        add_script(name + "-again", ["tree /"], Model().expect(script[:-1] + ["tree /"])[-1:])
    for name, options in READ_ONLY.items():
        path = add_image(name, 12000, *options, tree=sample)
        if name != "ext3":
            sh("e2fsck", "-fyD", path, ok=(0, 1))  # builds the directory index
    add_script("sample", ["tree /", "create /x 0644", "unlink /fast", "write /size1 0 5 1", "trunc /size1 0", "chmod /size1 0600",
                          "rename /size1 /y", "mkdir /z 0755"], expect_sample(sample) + [f"{n} {-errno.EROFS}" for n in range(2, 9)])

    # Changing a disk that Linux tools filled, with an index in its directory
    changes = ["unlink /many/entry-100-" + "n" * 20, "create /many/new 0644", "append /size49153 60000 3", "trunc /sparse 41000",
               "rename /many /d1/many", "unlink /size274437", "unlink /size1023", "rename /d1/d2 /up", "link /up/d3/d4/deep /size0b", "tree /"]
    path = add_image("indexed", 12000, "-t", "ext2", "-b", "1024", tree=sample)
    sh("e2fsck", "-fyD", path, ok=(0, 1))
    add_script("indexed", changes, expect_sample(sample, changes))

    # A clean ext3 can be written as ext2, as in Linux
    add_image("ext3w", 12000, "-t", "ext3", tree=sample)
    add_script("ext3w", changes, expect_sample(sample, changes))

    # A journal that was not replayed
    path = add_image("recover", 4000, "-t", "ext4", "-O", "^metadata_csum,^metadata_csum_seed")
    with open(path, "r+b") as f:
        f.seek(1024 + 96)
        incompat = int.from_bytes(f.read(4), "little")
        f.seek(1024 + 96)
        f.write((incompat | 4).to_bytes(4, "little"))
    path = add_image("unknown", 4000, "-t", "ext4", "-O", "^metadata_csum,^metadata_csum_seed")
    with open(path, "r+b") as f:
        f.seek(1024 + 96)
        f.write((incompat | 0x8000000).to_bytes(4, "little"))

    # No space, then no inodes, and use after that
    add_image("full", 1500, "-t", "ext2", "-b", "1024", "-N", "400")
    full = ["mkdir /a 0755", "mkdir /b 0755", "fill /a 100000", "write /a/f0 50000 60000 9", "append /a/f1 30000 2", "tree /",
            "unlink /a/f2", "unlink /a/f3", "fill /b 0", "mkdir /c 0755", "tree /b", "unlink /b/f5", "mkdir /c 0755", "write /b/f1 0 90000 4", "tree /"]
    add_script("full", full, None)

    add_image("cmds", 6000, "-t", "ext2")
    damaged = 16
    for i in range(damaged):
        rng = random.Random(7000 + i)
        data = bytearray(bases[i % len(bases)])
        damage(data, rng, rng.choice([1, 2, 5]))
        files[f"/home/bad{i}.img"] = os.path.join(work, f"vm-bad{i}.img")
        with open(files[f"/home/bad{i}.img"], "wb") as f:
            f.write(data)
    add_script("bad", DAMAGE_OPS, None)
    before = {n: open(files[f"/home/{n}.img"], "rb").read() for n in READ_ONLY}

    with KernelVM(files) as vm:
        g = Guest(vm, work)
        vm.run("mkdir /mnt ; mkdir /mnt/e")
        for name in EXT2:
            g.ops(name, name)
            g.ops(name, name + "-again")
        for name in READ_ONLY:
            vm.check(f"mount /home/{name}.img /mnt/e ; mount", f"/mnt/e {name[:4]} ro")
            vm.run("umount /mnt/e")
            vm.run("/usr/bin/cp /home/sample.in /home/sample-" + name + ".in")
            g.ops(name, "sample-" + name)
        g.ops("indexed", "indexed")
        g.ops("ext3w", "ext3w", "-t ext2")
        g.ops("full", "full")
        vm.check("mount /home/recover.img /mnt/e", "journal needs recovery", absent=("mount: /",))
        vm.check("mount ; umount /mnt/e", "ext4 ro")
        vm.check("mount -t ext2 /home/recover.img /mnt/e", "unknown or damaged")
        vm.check("mount /home/unknown.img /mnt/e", "unsupported features 0x8000000", "unknown or damaged")
        shell_commands(vm)
        for i in range(damaged):
            vm.run(f"mount /home/bad{i}.img /mnt/e ; /home/ops.elf /home/bad.in /home/bad.out /mnt/e ; umount /mnt/e", timeout=60)
            vm.check("mount", absent=("ext2", "ext4"))
        vm.check("cat /proc/partitions", absent=("loop",))
        for word in ("PAGE FAULT", "PANIC", "ASSERTION", "WARNING: mutex 'ext'"):
            if word in vm.console:
                raise AssertionError(vm.console[-3000:])
        vm.poweroff()

        for name in EXT2:
            compare(read_lines(g.fetch(name + ".out")), want[name], name)
            compare(without_links(read_lines(g.fetch(name + "-again.out"))), without_links(want[name]), name + " after mounting again")
        for name in READ_ONLY:
            compare(read_lines(g.fetch(f"sample-{name}.out")), want["sample"], name)
            if open(g.fetch(name + ".img"), "rb").read() != before[name]:
                raise AssertionError(name + ": reading changed the disk")
        for name in ("indexed", "ext3w"):
            compare(read_lines(g.fetch(name + ".out")), want[name], name)
        for name in [*EXT2, "indexed", "ext3w"]:
            path = g.fetch(name + ".img")
            fsck(path)
            compare(debugfs_lines(path, work), without_links(want[name]), name + " read by debugfs")
        check_full(g, full)
        fsck(g.fetch("cmds.img"))


def check_full(g, script):
    path, out = g.fetch("full.img"), read_lines(g.fetch("full.out"))
    fsck(path)
    result = {int(x.split()[0]): int(x.split()[1]) for x in out if x[0].isdigit()}
    last_tree = out[out.index("14 90000") + 1:] if "14 90000" in out else []
    if (result[3], result[9], result[10]) != (-errno.ENOSPC,) * 3 or result[13] != 0 or not last_tree:
        raise AssertionError(f"full disk: {result}")
    if any(rc != 0 for nr, rc in result.items() if script[nr - 1].split()[0] in ("tree", "unlink")):
        raise AssertionError(f"full disk: {result}")
    compare(debugfs_lines(path, g.work), without_links(last_tree), "full disk read by debugfs")


def main():
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        sample_tree(os.path.join(work, "sample"), 5, big=False)
        bases = []
        for options in (["-t", "ext2", "-b", "1024", "-I", "128"], ["-t", "ext2", "-b", "4096"],
                        ["-t", "ext4", "-O", "^metadata_csum,^has_journal"], ["-t", "ext4", "-b", "1024", "-O", "^has_journal"]):
            with open(mkfs(os.path.join(work, "base.img"), 3000, "-N", "1200", *options, tree=os.path.join(work, "sample")), "rb") as f:
                bases.append(f.read())
        on_host(work, bases)
        in_vm(work, bases)
    print("ALL EXT TESTS PASSED")


if __name__ == "__main__":
    main()
