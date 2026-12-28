#!/usr/bin/env python3
"""
File systems in src/fs: iso9660, squashfs, exfat, minix, cramfs and overlay.

First on the host: the drivers are built as a normal program with sanitizers
(tools/fshost), compared with the source tree, and fed damaged images with fixed
seeds. Then in the VM, through mount(2) and the shell.

    hwtest_fs.py [host|vm]      only one of the two parts
"""

import hashlib
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

MTIME = 1_600_000_000


def sh(*cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **kw)
    if r.returncode != 0:
        raise AssertionError(f"{' '.join(map(str, cmd))[:300]} failed ({r.returncode}):\n{r.stdout[-3000:]}")
    return r.stdout


def make_tree(top, rnd):
    """A source tree with the shapes that break file systems"""
    def put(path, data, mode=0o644):
        full = os.path.join(top, path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)
        os.chmod(full, mode)

    text = b"".join(b"line %d of a file that compresses well\n" % i for i in range(9000))
    for size in (0, 1, 511, 2047, 2048, 2049, 4096, 131071, 131072, 131073):
        put(f"sizes/s{size}", rnd.randbytes(size))
    put("hello.txt", b"hello from the image\n")
    put("run.sh", b"#!/bin/sh\necho ok\n", 0o755)
    put("private", b"secret\n", 0o600)
    put("text.log", text)
    put("random.bin", rnd.randbytes(1_500_000))
    put("mixed.bin", text[:200_000] + rnd.randbytes(150_000) + bytes(400_000) + text[:77_777])
    put("zeros.bin", bytes(700_001))
    put("name with spaces.txt", b"spaces\n")
    put("UPPER.TXT", b"upper\n")
    put(".hidden", b"hidden\n")
    put("n" * 200 + ".txt", b"long name\n")
    put("\u00fcml\u00e4ut-\u65e5\u672c.txt", "unicode\n".encode())
    put("/".join(f"level{i}" for i in range(12)) + "/deep.txt", b"twelve levels down\n")
    for i in range(1200):
        put(f"many/file-number-{i:04}.dat", b"%d\n" % i * (i % 50))
    os.makedirs(os.path.join(top, "empty"))
    os.link(os.path.join(top, "mixed.bin"), os.path.join(top, "sizes/hard"))
    links = {"link": "hello.txt", "abs": "/etc/passwd", "up": "level0/../sizes/s511", "dirlink": "many",
             "level0/level1/back": "../../hello.txt", "dangling": "nowhere/at/all", "longlink": "/".join(["component"] * 40)}
    for name, target in links.items():
        os.symlink(target, os.path.join(top, name))
    for base, dirs, files in os.walk(top):
        for n in dirs + files:
            os.utime(os.path.join(base, n), (MTIME, MTIME), follow_symlinks=False)
    os.utime(top, (MTIME, MTIME))


def describe(top):
    """The tree in the format of `fshost dump`, sorted"""
    out = []
    for base, dirs, files in os.walk(top):
        for n in dirs + files:
            full = os.path.join(base, n)
            rel = "/" + os.path.relpath(full, top)
            st = os.lstat(full)
            if os.path.islink(full):
                out.append(f"l {rel} -> {os.readlink(full)}")
            elif os.path.isdir(full):
                out.append(f"d {st.st_mode & 0o7777:o} {int(st.st_mtime)} {rel}")
            else:
                with open(full, "rb") as f:
                    digest = hashlib.sha256(f.read()).hexdigest()
                out.append(f"f {st.st_mode & 0o7777:o} {st.st_size} {int(st.st_mtime)} {digest} {rel}")
    return sorted(out)


def compare(what, got, want):
    got, want = sorted(got), sorted(want)
    if got != want:
        missing, extra = sorted(set(want) - set(got)), sorted(set(got) - set(want))
        raise AssertionError(f"{what}: {len(missing)} missing, {len(extra)} unexpected\n  - "
                             + "\n  - ".join(missing[:8]) + "\n  + " + "\n  + ".join(extra[:8]))


def dump(tool, kind, image, options=""):
    r = subprocess.run([tool, "dump", kind, image, options], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    text = r.stdout.decode("utf-8", "surrogateescape")
    if r.returncode != 0:
        raise AssertionError(f"dump {kind} {image}: exit {r.returncode}\n{text[-3000:]}")
    return text.splitlines()


def fuzz(tool, kind, image, seed, count):
    out = sh(tool, "fuzz", kind, image, seed, count)
    print(f"  fuzz {kind} {os.path.basename(image)}: {out.strip()}")


def strip_meta(lines, fold=False):
    """Without modes and times, for formats that have none"""
    out = []
    for l in lines:
        p = l.split(" ")
        if p[0] == "f":
            l = " ".join(["f", p[2], p[4]] + p[5:])
        elif p[0] == "d":
            l = " ".join(["d"] + p[3:])
        out.append(l.lower() if fold else l)
    return out


# ---- iso9660 -------------------------------------------------------------------


def iso_image(tree, joliet=False):
    """
    Our own ISO: plain names plus optional Joliet. tree: {name: bytes | [bytes, bytes...] | dict};
    a list gives a file with several extents, which are placed apart and in reverse order.
    """
    S = 2048
    img = bytearray(S * 16)
    data = {}

    def both16(v):
        return v.to_bytes(2, "little") + v.to_bytes(2, "big")

    def both32(v):
        return v.to_bytes(4, "little") + v.to_bytes(4, "big")

    def record(name, block, size, flags):
        r = bytes([0, 0]) + both32(block) + both32(size) + bytes([120, 9, 13, 12, 26, 40, 0]) + bytes([flags, 0, 0]) + both16(1)
        r += bytes([len(name)]) + name + (b"" if len(name) % 2 else b"\0")
        return bytes([len(r)]) + r[1:]

    img += bytes(S * 3)     # descriptors, filled in below
    blob = bytearray()
    base = len(img) // S

    def place(chunk):
        at = base + len(blob) // S
        blob.extend(chunk + bytes(-len(chunk) % S))
        return at

    def files(items):
        for v in items.values():
            if isinstance(v, dict):
                files(v)
            else:
                parts = v if isinstance(v, list) else [v]
                blocks = []
                for p in reversed(parts):
                    blocks.insert(0, place(p))
                    place(b"gap")
                data[id(v)] = list(zip(blocks, parts))

    def directory(items, parent, encode):
        # Reserve the space first, since the entries of children need our block
        names = [(encode(n, isinstance(v, dict)), v) for n, v in items.items()]
        names.sort(key=lambda x: x[0])
        used = 34 * 2
        for n, v in names:
            for _ in range(len(data[id(v)]) if not isinstance(v, dict) else 1):
                length = len(record(n, 0, 0, 0))
                if used % S + length > S:
                    used += S - used % S
                used += length
        size = (used + S - 1) // S * S
        me = place(bytes(size))
        out = bytearray()

        def emit(r):
            if len(out) % S + len(r) > S:
                out.extend(bytes(S - len(out) % S))
            out.extend(r)

        emit(record(b"\0", me, size, 2))
        emit(record(b"\1", parent or me, size, 2))
        for n, v in names:
            if isinstance(v, dict):
                b, s = directory(v, me, encode)
                emit(record(n, b, s, 2))
            else:
                parts = data[id(v)]
                for i, (b, p) in enumerate(parts):
                    emit(record(n, b, len(p), 0x80 if i + 1 < len(parts) else 0))
        blob[(me - base) * S:(me - base) * S + len(out)] = out
        return me, size

    files(tree)
    plain = directory(tree, 0, lambda n, d: n.upper().encode() + (b"" if d else b";1"))
    uni = directory(tree, 0, lambda n, d: (n + ("" if d else ";1")).encode("utf-16-be")) if joliet else None
    total = base + len(blob) // S

    def descriptor(kind, root):
        d = bytearray(S)
        d[0:7] = bytes([kind]) + b"CD001\1"
        d[8:72] = b" " * 64
        d[80:88] = both32(total)
        d[120:124] = d[124:128] = both16(1)
        d[128:132] = both16(S)
        d[156:190] = record(b"\0", root[0], root[1], 2)
        if kind == 2:
            d[88:91] = b"%/E"
        d[881] = 1
        return d

    img[16 * S:17 * S] = descriptor(1, plain)
    if uni:
        img[17 * S:18 * S] = descriptor(2, uni)
    end = 18 if uni else 17
    img[end * S:end * S + 7] = b"\xffCD001\1"
    return bytes(img + blob)


def flat(tree, top=""):
    """The lines of `fshost dump` for a tree given as a dict, without modes and times"""
    out = []
    for n, v in tree.items():
        path = f"{top}/{n}"
        if isinstance(v, dict):
            out += [f"d {path}"] + flat(v, path)
        else:
            v = b"".join(v) if isinstance(v, list) else v
            out.append(f"f {len(v)} {hashlib.sha256(v).hexdigest()} {path}")
    return out


def test_iso(tool, work, src):
    want = describe(src)
    rock = f"{work}/rock.iso"
    sh("xorriso", "-as", "mkisofs", "-quiet", "-R", "-J", "-joliet-long", "-o", rock, src)
    compare("iso, Rock Ridge", dump(tool, "iso9660", rock), want)
    moved = f"{work}/moved.iso"     # directories below level 8 go to rr_moved
    sh("xorriso", "-as", "mkisofs", "-quiet", "-R", "-rr_reloc_dir", "rr_moved", "-o", moved, src)
    with open(moved, "rb") as f:
        if b"CL\x0c\x01" not in f.read():
            raise AssertionError("xorriso did not relocate the deep directories")
    compare("iso, relocated directories", dump(tool, "iso9660", moved), want)
    rnd = random.Random(5)
    parts = [rnd.randbytes(2048 * 3), rnd.randbytes(2048 * 70), rnd.randbytes(5000)]
    tree = {"readme.txt": b"plain names\n", "multi.bin": parts, "dir": {"sub": {"x.dat": b"x" * 3000}, "empty": {}},
            "many": {f"f{i}.txt": b"%d" % i for i in range(200)}}
    path = f"{work}/plain.iso"
    with open(path, "wb") as f:
        f.write(iso_image(tree))
    compare("iso, plain names and extents", strip_meta(dump(tool, "iso9660", path)), flat(tree))
    tree = {"Mixed Case Name.txt": b"joliet\n", "\u00fc\u65e5\u672c.bin": parts, "Dir": {"in": b"in"}}
    path = f"{work}/joliet.iso"
    with open(path, "wb") as f:
        f.write(iso_image(tree, joliet=True))
    compare("iso, Joliet", strip_meta(dump(tool, "iso9660", path)), flat(tree))
    lower = strip_meta(dump(tool, "iso9660", path, "nojoliet"))
    if not any(l.endswith("/mixed case name.txt") for l in lower):
        raise AssertionError(f"nojoliet: {lower}")
    small = f"{work}/small"
    make_small(small)
    img = f"{work}/fuzz.iso"
    sh("xorriso", "-as", "mkisofs", "-quiet", "-R", "-rr_reloc_dir", "rr_moved", "-o", img, small)
    fuzz(tool, "iso9660", img, 1, 3000)
    fuzz(tool, "iso9660", path, 50000, 1000)


# ---- squashfs ------------------------------------------------------------------


def test_squashfs(tool, work, src):
    want = describe(src)
    configs = {"default": [], "4k": ["-b", "4096"], "1m": ["-b", "1M", "-always-use-fragments"], "nofrag": ["-no-fragments"],
               "raw": ["-noI", "-noD", "-noF"], "mixed": ["-noI", "-b", "16K", "-no-duplicates", "-no-sparse"]}
    for name, options in configs.items():
        path = f"{work}/{name}.sqsh"
        sh("mksquashfs", src, path, "-comp", "gzip", "-quiet", "-no-progress", *options)
        compare(f"squashfs {name}", dump(tool, "squashfs", path), want)
    with open(f"{work}/default.sqsh", "rb") as f:
        good = f.read()
    for at, value, what in ((20, 4, "xz"), (28, 3, "version 3")):
        bad = bytearray(good)
        bad[at] = value
        path = f"{work}/bad.sqsh"
        with open(path, "wb") as f:
            f.write(bad)
        r = subprocess.run([tool, "dump", "squashfs", path], stdout=subprocess.PIPE, text=True)
        if r.stdout != "mount: -95\n": # EOPNOTSUPP
            raise AssertionError(f"{what} should be reported as unsupported: {r.stdout}")
    small = f"{work}/small"
    make_small(small)
    for i, options in enumerate(([], ["-noI", "-noF", "-b", "4096"])): # raw metadata lets damage get past the checksum
        img = f"{work}/fuzz{i}.sqsh"
        sh("mksquashfs", small, img, "-comp", "gzip", "-quiet", "-no-progress", "-nopad", *options)
        with open(img, "ab") as f:
            f.write(bytes(-os.path.getsize(img) % 512))
        fuzz(tool, "squashfs", img, 1, 4000)


def make_small(top):
    """A few small files, so that most of an image is metadata"""
    if os.path.exists(top):
        return
    os.makedirs(top + "/a/b/c/d/e/f/g/h/i")
    for i in range(12):
        with open(f"{top}/a/file{i}", "wb") as f:
            f.write(b"content %d\n" % i * (i * 40))
    with open(f"{top}/a/b/big", "wb") as f:
        f.write(b"".join(b"%d," % i for i in range(9000)))
    os.symlink("../b/big", f"{top}/a/b/c/link")


def host_part(work):
    tool = f"{work}/fshost"
    sh("bash", f"{HERE}/fshost/build.sh", tool)
    src = f"{work}/src"
    make_tree(src, random.Random(1))
    test_iso(tool, work, src)
    test_squashfs(tool, work, src)
    test_overlay(tool)


# ---- in the VM -----------------------------------------------------------------


def write_sums(top, path, skip=()):
    """A list for sha256sum -c"""
    with open(path, "w", encoding="utf-8") as out:
        for line in describe(top):
            p = line.split(" ", 5)
            if p[0] == "f" and p[5] not in skip:
                out.write(f"{p[4]}  .{p[5]}\n")


def vm_read_only(vm, image, kind, entries):
    """Mount an image of the source tree and compare everything in it"""
    vm.check(f"mount /home/{image} /mnt ; mount", f"/home/{image} /mnt {kind} ro")
    vm.check("cd /mnt ; /usr/bin/sha256sum -c -s /home/sums ; echo RC=$? ; cd /", "RC=0", timeout=60)
    vm.check("/usr/bin/find /mnt | /usr/bin/wc -l", f"\n{entries}\n", timeout=60)
    vm.check("cat /mnt/link ; /usr/bin/readlink /mnt/up", "hello from the image", "level0/../sizes/s511")
    vm.check("cat /mnt/dirlink/file-number-0001.dat ; cat /mnt/level0/level1/back", "1", "hello from")
    vm.check("/mnt/run.sh", "ok")
    vm.run("echo x > /mnt/new ; rm /mnt/hello.txt ; mkdir /mnt/d ; mv /mnt/hello.txt /mnt/h2 ; echo x >> /mnt/hello.txt")
    vm.check("ls /mnt ; cat /mnt/hello.txt", "hello from the image", absent=("h2", "\nd\n", "\nnew\n"))
    vm.check("cd /mnt/many ; umount /mnt ; cd /", "busy")
    vm.check("umount /mnt ; echo RC=$?", "RC=0")


# Changes of all kinds, made in a plain copy and in the overlay: both must end up the same
CHANGES = r"""
export PATH=/usr/bin
cd $1 || exit 1
t() { "$@" || echo "BAD: $*"; }
f() { "$@" 2> /dev/null && echo "BAD: should fail: $*"; }
t rm -f sizes/hard  # a copy-up separates hard links, as on Linux
echo appended >> hello.txt
echo replaced > private
t cp random.bin copy.bin
t rm random.bin
t dd if=/home/patch of=mixed.bin bs=1000 seek=300 conv=notrunc 2> /dev/null
t dd if=/home/patch of=new-sparse bs=1000 seek=50 2> /dev/null
t truncate -s 1000 text.log
t truncate -s 5000 sizes/s2049
: > zeros.bin
t rm sizes/s0
echo again > sizes/s0
t mv sizes/s1 sizes/s1-moved
t mv sizes/s511 level0/level1/
t mv sizes/s4096 sizes/s2048
t mkdir -p new/a/b
echo deep > new/a/b/c
t mv new/a new/z
t mv new other
t mv many renamed-many
t rm -r renamed-many
t mkdir many
echo only > many/one
t rm -r level0/level1/level2
t mkdir level0/level1/level2
t rmdir empty
f rmdir sizes
f rmdir empty
f rm nothing
f mkdir sizes
f mv sizes sizes/below
t ln -s hello.txt newlink
t rm link
t mv .hidden shown
t chmod 755 hello.txt
( echo one ; rm UPPER.TXT ; echo two ) > while-removing
t test ! -e UPPER.TXT
f cat link
t test "$(cat newlink)" = "$(cat hello.txt)"
exec 5< private
echo later >> private
t test "$(cat <&5)" = "$(cat private)"
t sync
"""

LIST = "cd %s ; /usr/bin/find . | /usr/bin/sort > /home/%s ; /usr/bin/find . -type f -exec /usr/bin/sha256sum {} + | /usr/bin/sort >> /home/%s ; cd /"


def vm_overlay(vm, entries):
    """Lower and upper directory on FAT and tmpfs. /mnt has the squashfs image of the source tree."""
    def listing(top, name):
        vm.run(LIST % (top, name, name), timeout=60)

    def same(a, b):
        vm.check(f"/usr/bin/diff /home/{a} /home/{b} ; echo RC=$? ; /usr/bin/wc -l /home/{a}", "RC=0", absent=("\n0 /",))

    def changes(top):
        vm.check(f"/bin/busybox ash /home/changes.sh {top} ; echo RC=$?", "RC=0", absent=("BAD", "not found"), timeout=90)

    # A smaller tree: thousands of files on FAT take long
    vm.run("mkdir /home/low ; mkdir /home/plain ; mkdir /ov ; mkdir /home/up ; mkdir /run/up ; mkdir /run/low ; mkdir /run/plain")
    vm.run("/usr/bin/cp -r /mnt /run/full ; /usr/bin/cp -r /mnt /run/t ; /usr/bin/rm -r /run/t/many ; /usr/bin/cp -r /mnt/sizes /run/t/many", timeout=60)
    for d in ("/home/low", "/home/plain", "/run/low", "/run/plain"):
        vm.run(f"/usr/bin/cp -r /run/t/. {d}/", timeout=60)
    # The model is a plain copy on the same kind of file system as the lower directory
    for low, up, plain in (("/home/low", "/run/up", "/home/plain"), ("/home/low", "/home/up", 0),
                           ("/run/low", "/home/up", "/run/plain"), ("/mnt", "/run/up", "/run/full")):
        print(f"  overlay: {up} on {low}")
        options = f"-t overlay -o lowerdir={low},upperdir={up}"
        listing(low, "low.txt")
        if plain:
            changes(plain)
            listing(plain, "plain.txt")
        vm.check(f"mount {options} none /ov ; mount", "/ov overlay rw")
        listing("/ov", "after.txt")
        same("low.txt", "after.txt")
        changes("/ov")
        listing("/ov", "after.txt")
        same("plain.txt", "after.txt")
        vm.check("cd /ov/many ; umount /ov ; cd /", "busy")
        vm.check("umount /ov ; echo RC=$? ; ls /ov", "RC=0", absent=("hello",))
        # The upper directory alone gives the same view again
        vm.check(f"ls {up}", ".wh.link", "hello.txt")
        vm.check(f"mount {options} none /ov ; echo RC=$?", "RC=0")
        listing("/ov", "after.txt")
        same("plain.txt", "after.txt")
        vm.run("umount /ov")
        listing(low, "after.txt")
        same("low.txt", "after.txt")
        vm.check(f"/usr/bin/rm -r {up} ; mkdir {up} ; ls {up}", absent=("hello",))
    vm.check("cd /mnt ; /usr/bin/sha256sum -c -s /home/sums ; echo RC=$? ; cd /", "RC=0", timeout=60)

    # Read-only, wrong options, and layers that must not go away
    vm.check("mount -t overlay -o lowerdir=/home/low none /ov ; mount", "/ov overlay")
    vm.run("echo x > /ov/new ; rm /ov/hello.txt ; echo y > /ov/hello.txt")
    vm.check("cat /ov/hello.txt ; ls /ov", "hello from the image", absent=("new\n",))
    vm.run("umount /ov")
    for bad in ("upperdir=/run/up", "lowerdir=/home/low,upperdir=/home/low/sizes", "lowerdir=/home/low,upperdir=/home/low",
                "lowerdir=/nothing,upperdir=/run/up", "lowerdir=/home/low/hello.txt,upperdir=/run/up"):
        vm.check(f"mount -t overlay -o {bad} none /ov ; echo RC=$?", "RC=1")
    vm.check("mount -t overlay -o lowerdir=/mnt,upperdir=/run/up none /ov ; umount /mnt", "busy")
    # Programs run from it, agents write to it but not to the lower directory
    vm.check("/ov/run.sh", "ok")
    vm.run("agentctl create w --fs-read / --fs-write /ov --exec /")
    vm.check("agentctl run 1 /bin/cp.elf /ov/hello.txt /ov/by-agent ; cat /ov/by-agent /run/up/by-agent", "image\nhello from the image")
    vm.check("umount /ov ; echo RC=$?", "RC=0")
    vm.run("/usr/bin/rm -r /home/low /home/plain /home/up /run/low /run/up /run/t /run/full /run/plain", timeout=60)


def vm_part(work):
    from kernel_vm import KernelVM
    src = f"{work}/src"
    if not os.path.exists(src):
        make_tree(src, random.Random(1))
    entries = len(describe(src)) + 1
    write_sums(src, f"{work}/sums")
    sh("xorriso", "-as", "mkisofs", "-quiet", "-R", "-rr_reloc_dir", "rr_moved", "-o", f"{work}/vm.iso", src)
    sh("mksquashfs", src, f"{work}/vm.sqsh", "-comp", "gzip", "-quiet", "-no-progress")
    with open(f"{work}/changes.sh", "w") as f:
        f.write(CHANGES)
    with open(f"{work}/patch", "wb") as f:
        f.write(random.Random(9).randbytes(12345))
    files = {"/home/" + n: f"{work}/{n}" for n in ("sums", "vm.iso", "vm.sqsh", "changes.sh", "patch")}
    with KernelVM(files) as vm:
        vm.run("mkdir /mnt")
        vm_read_only(vm, "vm.iso", "iso9660", entries)
        vm_read_only(vm, "vm.sqsh", "squashfs", entries)
        vm.check("mount /home/vm.sqsh /mnt ; echo RC=$?", "RC=0")
        vm_overlay(vm, entries)
        vm.check("umount /mnt ; echo RC=$?", "RC=0")
        if "PAGE FAULT" in vm.console or "PANIC" in vm.console:
            raise AssertionError(vm.console[-3000:])
        vm.check("cat /proc/partitions", absent=("loop",))
        vm.poweroff()


def test_overlay(tool):
    for seed in range(1, 25):
        out = sh(tool, "overlay", seed, 1500)
        print("  " + out.strip())


def main():
    parts = sys.argv[1:] or ["host", "vm"]
    work = tempfile.mkdtemp(prefix="myos_fs_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
    try:
        if "host" in parts:
            host_part(work)
        if "vm" in parts:
            vm_part(work)
    finally:
        if os.environ.get("MYOS_KEEP"):
            print("kept", work)
        else:
            shutil.rmtree(work, ignore_errors=True)
    print("ALL FILE SYSTEM TESTS PASSED")


if __name__ == "__main__":
    main()
