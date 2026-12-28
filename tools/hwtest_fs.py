#!/usr/bin/env python3
"""
File systems in src/fs: iso9660, squashfs, exfat, minix and cramfs, and (as hwtest_overlay.py) overlay.

First on the host: the drivers are built as a normal program with sanitizers
(tools/fshost), compared with the source tree, and fed damaged images with fixed
seeds. Then in the VM, through mount(2) and the shell.

    hwtest_fs.py [host|vm|overlay]      only this part
"""

import hashlib
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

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
    fuzz(tool, "iso9660", img, 1, 2000)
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
        fuzz(tool, "squashfs", img, 1, 1500)


# ---- exfat ---------------------------------------------------------------------

# There may be no mkfs.exfat or fsck.exfat here, so this is our own, after the specification
# of Microsoft. GRUB has an independent reader, which test_exfat asks for a second opinion.

UPCASE = [ord(chr(c).upper()) if len(chr(c).upper()) == 1 and ord(chr(c).upper()) < 0x10000 and not 0xD800 <= c < 0xE000 else c
          for c in range(0x10000)]


def ror(v, bits):
    return (v >> 1) | ((v & 1) << (bits - 1))


def ex_checksum(data, bits, skip=()):
    s = 0
    for i, b in enumerate(data):
        if i not in skip:
            s = (ror(s, bits) + b) & ((1 << bits) - 1)
    return s


def units(name):
    raw = name.encode("utf-16-le")
    return [raw[i] | raw[i + 1] << 8 for i in range(0, len(raw), 2)]


def ex_hash(name):
    return ex_checksum(b"".join(UPCASE[u].to_bytes(2, "little") for u in units(name)), 16)


def exfat_image(tree, size, cluster=4096, sector=512, scatter=False):
    """tree: {name: bytes | (bytes, valid length) | dict}. scatter: no file has two clusters in a row."""
    P = struct.pack_into
    total = size // sector
    fat_at = 128
    count = (total - fat_at) * sector // (cluster + 4)
    fat_len = ((count + 2) * 4 + sector - 1) // sector
    heap = -(-(fat_at + fat_len) * sector // cluster) * cluster // sector
    count = (total - heap) * sector // cluster
    img = bytearray(size)
    fat = [0] * (count + 2)
    fat[0], fat[1] = 0xFFFFFFF8, 0xFFFFFFFF
    used = bytearray((count + 7) // 8)
    state = {"next": 2}

    def place(data, chain):
        """Store data; returns first cluster and whether it has a FAT chain"""
        n = -(-len(data) // cluster)
        if n == 0:
            return 0, True
        got = []
        for _ in range(n):
            got.append(state["next"])
            state["next"] += 2 if chain and scatter else 1
        for i, c in enumerate(got):
            used[(c - 2) // 8] |= 1 << (c - 2) % 8
            at = heap * sector + (c - 2) * cluster
            img[at:at + cluster] = data[i * cluster:(i + 1) * cluster].ljust(cluster, b"\0")
            if chain:
                fat[c] = got[i + 1] if i + 1 < n else 0xFFFFFFFF
        return got[0], chain

    def entry_set(name, attr, first, chain, valid, length):
        u = units(name)
        names = b""
        for i in range(0, len(u), 15):
            part = b"".join(x.to_bytes(2, "little") for x in u[i:i + 15])
            names += b"\xC1\0" + part.ljust(30, b"\0")
        stamp = (2020 - 1980) << 25 | 9 << 21 | 13 << 16 | 12 << 11 | 26 << 5 | 40 // 2
        e = bytearray(64)
        P("<BBHHHIIIBBBBB", e, 0, 0x85, 1 + len(names) // 32, 0, attr, 0, stamp, stamp, stamp, 0, 0, 0x80, 0x80, 0x80)
        P("<BBBBHHQIIQ", e, 32, 0xC0, 1 | (0 if chain or not first else 2), 0, len(u), ex_hash(name), 0, valid, 0, first, length)
        e += names
        P("<H", e, 2, ex_checksum(e, 16, (2, 3)))
        return bytes(e)

    def directory(items, head=b"", root=False):
        out = bytearray(head)
        for i, (n, v) in enumerate(items.items()):
            if i % 5 == 1: # a deleted file in between
                gone = bytearray(entry_set("deleted file", 0x20, 0, True, 0, 0))
                for k in range(0, len(gone), 32):
                    gone[k] &= 0x7F
                out += gone
            if isinstance(v, dict):
                first, length = directory(v)
                out += entry_set(n, 0x10, first, True, length, length)
            else:
                data, valid = v if isinstance(v, tuple) else (v, len(v))
                raw = data[:valid] + b"\xAA" * (len(data) - valid)     # what is behind the valid part must not show
                first, chain = place(raw, scatter or i % 3 == 0)
                out += entry_set(n, 0x20, first, chain, valid, len(data))
        n = max(1, -(-len(out) // cluster))
        first, _ = place(bytes(out).ljust(n * cluster, b"\0"), True)
        return first, n * cluster

    bitmap_first = state["next"]
    state["next"] += -(-len(used) // cluster)
    for c in range(bitmap_first, state["next"]):
        used[(c - 2) // 8] |= 1 << (c - 2) % 8
        fat[c] = c + 1 if c + 1 < state["next"] else 0xFFFFFFFF
    table, c = bytearray(), 0
    while c < 0x10000:
        run = c
        while run < 0x10000 and UPCASE[run] == run:
            run += 1
        if run - c > 2:
            n = min(run - c, 0xFFFE)
            table += struct.pack("<HH", 0xFFFF, n)
            c += n
        else:
            table += struct.pack("<H", UPCASE[c])
            c += 1
    up_first, _ = place(bytes(table), True)
    head = bytearray(96)
    head[0:4] = b"\x83\x04T\0"
    head[4:10] = "EST".encode("utf-16-le")
    P("<BB18xIQ", head, 32, 0x81, 0, bitmap_first, len(used))
    P("<B3xI12xIQ", head, 64, 0x82, ex_checksum(table, 32), up_first, len(table))
    root, _ = directory(tree, bytes(head))
    at = heap * sector + (bitmap_first - 2) * cluster
    img[at:at + len(used)] = used
    P(f"<{len(fat)}I", img, fat_at * sector, *fat)
    boot = bytearray(sector * 11)
    boot[0:11] = b"\xEB\x76\x90EXFAT   "
    P("<QQIIIIIIHHBBBBB", boot, 64, 0, total, fat_at, fat_len, heap, count, root, 0x1234, 0x100, 0,
      sector.bit_length() - 1, (cluster // sector).bit_length() - 1, 1, 0x80, 0xFF)
    boot[510:512] = b"\x55\xAA"
    for i in range(1, 9):
        P("<I", boot, sector * (i + 1) - 4, 0xAA550000)
    boot += ex_checksum(boot, 32, (106, 107, 112)).to_bytes(4, "little") * (sector // 4)
    img[0:len(boot)] = img[len(boot):2 * len(boot)] = boot
    return bytes(img)


def exfat_check(path):
    """Check everything in an image, and return its tree in the format of `fshost dump` without meta data"""
    with open(path, "rb") as f:
        img = f.read()
    U = struct.unpack_from
    _, total, fat_at, fat_len, heap, count, root, _, rev, flags, ss, cs, fats = U("<QQIIIIIIHHBBB", img, 64)
    sector, cluster = 1 << ss, 1 << ss + cs
    want = U("<I", img, 11 * sector)[0]

    def need(ok, what):
        if not ok:
            raise AssertionError(f"{path}: {what}")

    need(img[3:11] == b"EXFAT   " and ex_checksum(img[:11 * sector], 32, (106, 107, 112)) == want, "boot sector checksum")
    need(flags & 2 == 0, "the volume is marked dirty")
    fat = U(f"<{count + 2}I", img, fat_at * sector)
    owner = {}
    out = []

    def clusters(first, length, chained, who):
        n = -(-length // cluster)
        got, c = [], first
        if length == 0:
            need(first == 0, f"{who}: a cluster, but no size")
            return got
        while True:
            need(2 <= c < count + 2, f"{who}: cluster {c}")
            need(c not in owner, f"{who}: cluster {c} belongs to {owner.get(c)}")
            owner[c] = who
            got.append(c)
            if length >= 0 and len(got) == n:
                need(not chained or fat[c] == 0xFFFFFFFF, f"{who}: the chain goes on after {n} clusters")
                return got
            if length < 0 and fat[c] == 0xFFFFFFFF:
                return got
            c = fat[c] if chained else c + 1

    def content(cl):
        return b"".join(img[heap * sector + (c - 2) * cluster:heap * sector + (c - 1) * cluster] for c in cl)

    def walk(data, top):
        names, i, ended = set(), 0, False
        while i < len(data):
            e = data[i:i + 32]
            kind = e[0]
            need(not ended or kind == 0, f"{top}: an entry after the end")
            i += 32
            if kind == 0:
                ended = True
            elif kind == 0x81:
                first, length = U("<IQ", e, 20)
                walk.bitmap = content(clusters(first, length, True, "bitmap"))[:length]
            elif kind == 0x82:
                first, length = U("<IQ", e, 20)
                need(ex_checksum(content(clusters(first, length, True, "upcase"))[:length], 32) == U("<I", e, 4)[0], "upcase")
            elif kind == 0x85:
                n = e[1]
                s = data[i - 32:i + n * 32]
                need(len(s) == (n + 1) * 32 and ex_checksum(s, 16, (2, 3)) == U("<H", s, 2)[0], f"{top}: checksum of a set")
                need(s[32] == 0xC0 and all(s[k] == 0xC1 for k in range(64, len(s), 32)), f"{top}: entry types")
                fl, _, ln, h, _, valid, _, first, length = U("<BBBHHQIIQ", s, 33)
                raw = b"".join(s[k + 2:k + 32] for k in range(64, len(s), 32))
                name = raw[:ln * 2].decode("utf-16-le")
                full = f"{top}/{name}"
                need(n == 1 + -(-ln // 15) and not any(raw[ln * 2:]), f"{full}: name entries")
                need(ex_hash(name) == h, f"{full}: name hash")
                key = tuple(UPCASE[u] for u in units(name))
                need(key not in names, f"{full}: twice")
                names.add(key)
                need(fl & 1 and (first or fl == 1) and valid <= length, f"{full}: stream entry")
                cl = clusters(first, length, not fl & 2, full)
                if e[4] & 0x10:
                    need(length % cluster == 0 and valid == length, f"{full}: size of a directory")
                    out.append(f"d {full}")
                    walk(content(cl), full)
                else:
                    body = content(cl)[:valid] + bytes(length - valid)
                    out.append(f"f {length} {hashlib.sha256(body).hexdigest()} {full}")
                i += n * 32
            else:
                need(kind < 0x80 or kind == 0x83, f"{top}: entry {kind:#x}")

    walk(content(clusters(root, -1, True, "root")), "")
    used = {c + 2 for c in range(count) if walk.bitmap[c // 8] >> c % 8 & 1}
    need(used == set(owner), f"bitmap: {len(used - set(owner))} clusters lost, {len(set(owner) - used)} not marked")
    return out


def test_exfat(tool, work):
    rnd = random.Random(7)
    big = rnd.randbytes(300_000)
    tree = {"hello.txt": b"hello from the image\n", "empty": b"", "big.bin": big, "Mixed Case.TXT": b"case\n",
            "half.bin": (big[:50_000] + bytes(50_000), 50_000), "exact.bin": big[:8192], "none.bin": (bytes(10_000), 0),
            "\u00fcml\u00e4ut-\u65e5\u672c-\U0001F600.txt": b"unicode\n", "n" * 200: b"long\n", "sub": {"deep": {"er": {"x": b"x" * 5000}}, "e": {}},
            "many": {f"file number {i}.dat": b"%d" % i for i in range(300)}}
    want = flat({k: v[0] if isinstance(v, tuple) else v for k, v in tree.items()})
    for name, options in (("plain", {}), ("scatter", {"scatter": True}), ("big", {"cluster": 32768}), ("4k", {"sector": 4096, "cluster": 16384}),
                          ("tiny", {"cluster": 1024, "scatter": True})):
        path = f"{work}/{name}.exfat"
        with open(path, "wb") as f:
            f.write(exfat_image(tree, max(14 << 20, 1500 * options.get("cluster", 0)), **options))
        compare(f"exfat {name}, own checker", exfat_check(path), want)
        got = dump(tool, "exfat", path)
        compare(f"exfat {name}", strip_meta(got), want)
        if not any(f" {MTIME} " in l and l.endswith("/hello.txt") for l in got):
            raise AssertionError("exfat: wrong time")
        if shutil.which("grub-fstest"):
            for file in ("big.bin", "sub/deep/er/x", "many/file number 299.dat"):
                node = tree
                for part in file.split("/"):
                    node = node[part]
                r = subprocess.run(["grub-fstest", path, "cat", "/" + file], stdout=subprocess.PIPE)
                if r.stdout != node:
                    raise AssertionError(f"GRUB reads something else from {path}: {file}")
        out = sh(tool, "write", "exfat", path, 1, 600)
        lines = exfat_check(path)
        compare(f"exfat {name} after writing", strip_meta(dump(tool, "exfat", path)), lines)
        print(f"  {out.strip()}, {len(lines)} files in the end")
    path = f"{work}/tight.exfat"
    for seed in range(4): # nearly full: everything may fail, but the volume must stay right
        with open(path, "wb") as f:
            f.write(exfat_image({"a": big, "b": {"c": big}}, 900_000 // 4096 * 4096, cluster=512 << seed))
        out = sh(tool, "write", "exfat", path, seed, 600, "tight")
        lines = exfat_check(path)
        print(f"  {out.strip()}, tight, {len(lines)} files in the end")
    del tree["big.bin"], tree["many"]
    path = f"{work}/fuzz.exfat"
    with open(path, "wb") as f:
        f.write(exfat_image(tree, 400 << 10, cluster=512, scatter=True))
    fuzz(tool, "exfat", path, 1, 1000)


# ---- minix and cramfs ----------------------------------------------------------


def minix_image(tree, version, name_len=30, block=1024):
    """tree: {name: bytes | ("link", target) | dict}. Runs of zero blocks become holes."""
    B = block if version == 3 else 1024
    P = struct.pack_into
    width = 2 if version == 1 else 4
    isize = 32 if version == 1 else 64
    entry = 64 if version == 3 else name_len + 2
    nodes = []          # (mode, size, zone numbers)

    def count(items):
        return sum(1 + (count(v) if isinstance(v, dict) else 0) for v in items.values())

    inodes = count(tree) + 9
    zones = 24000
    imap, zmap = inodes // (B * 8) + 1, zones // (B * 8) + 1
    first = 2 + imap + zmap + -(-inodes * isize // B)
    data = bytearray()

    def zone(chunk):
        data.extend(chunk.ljust(B, b"\0"))
        return first + len(data) // B - 1

    def store(content):
        blocks = [content[i:i + B] for i in range(0, len(content), B)]
        num = [zone(b) if any(b) else 0 for b in blocks]
        per = B // width
        pack = lambda z: b"".join(x.to_bytes(width, "little") for x in z)
        out = (num[:7] + [0] * 10)[:7]
        rest = num[7:]
        for depth in range(1, 3 if version == 1 else 4):
            span = per ** depth
            part, rest = rest[:span], rest[span:]
            for _ in range(depth):
                part = [zone(pack(part[i:i + per])) if any(part[i:i + per]) else 0 for i in range(0, len(part), per)]
            out.append(part[0] if part else 0)
        assert not rest, "too large"
        return out

    def add(v, parent):
        me = len(nodes) + 1
        nodes.append(None)
        if isinstance(v, dict):
            num = {n: 0 for n in v}
            for n, c in v.items():
                num[n] = add(c, me)
            rows = [(me, "."), (parent or me, "..")] + [(i, n) for n, i in num.items()]
            rows.insert(3, (0, "deleted"))
            content = b"".join(i.to_bytes(4 if version == 3 else 2, "little") + n.encode().ljust(entry - (4 if version == 3 else 2), b"\0")
                               for i, n in rows)
            mode = 0o40755
        else:
            content, mode = (v[1].encode(), 0o120777) if isinstance(v, tuple) else (v, 0o100640)
        nodes[me - 1] = (mode, len(content), store(content))
        return me

    add(tree, 0)
    img = bytearray(B * zones)
    if version == 3:
        P("<IHHHHHHIIHHHB", img, 1024, inodes, 0, imap, zmap, first, 0, 0, 0x7FFFFFFF, zones, 0x4D5A, 0, B, 0)
    else:
        magic = {(1, 14): 0x137F, (1, 30): 0x138F, (2, 14): 0x2468, (2, 30): 0x2478}[version, name_len]
        P("<HHHHHHIHHI", img, 1024, inodes, zones if version == 1 else 0, imap, zmap, first, 0, 0x10081C00, magic, 1, zones)
    for i, (mode, size, z) in enumerate(nodes):
        at = (2 + imap + zmap) * B + i * isize
        if version == 1:
            P("<HHIIBB9H", img, at, mode, 0, size, MTIME, 0, 1, *z[:9])
        else:
            P("<HHHHIIII10I", img, at, mode, 1, 0, 0, size, MTIME, MTIME, MTIME, *z)
    used = first + len(data) // B
    assert used <= zones
    img[first * B:used * B] = data
    for i in range(len(nodes) + 1):
        img[2 * B + i // 8] |= 1 << i % 8
    for i in range(used - first + 1):
        img[(2 + imap) * B + i // 8] |= 1 << i % 8
    return bytes(img)


def cramfs_image(tree, shift=0):
    img = bytearray(76)

    def inode(v, name=b""):
        mode, size, at = v
        n = (len(name) + 3) // 4
        return struct.pack("<HHII", mode, 0, size, n | at // 4 << 6) + name.ljust(n * 4, b"\0")

    def add(v):
        if isinstance(v, dict):
            sub = {n.encode(): add(c) for n, c in v.items()}
            raw = b"".join(inode(sub[n], n) for n in sorted(sub))
            at = len(img)
            img.extend(raw)
            return 0o40755, len(raw), at if raw else 0
        content, mode = (v[1].encode(), 0o120777) if isinstance(v, tuple) else (v, 0o100640)
        if not content:
            return mode, 0, 0
        at = len(img)
        blocks = [content[i:i + 4096] for i in range(0, len(content), 4096)]
        img.extend(bytes(4 * len(blocks)))
        for i, b in enumerate(blocks):
            if any(b):
                img.extend(zlib.compress(b, 9))
            struct.pack_into("<I", img, at + 4 * i, len(img))
        img.extend(bytes(-len(img) % 4))
        return mode, len(content), at

    root = add(tree)
    img.extend(bytes(-len(img) % 4096))
    struct.pack_into("<IIII", img, 0, 0x28CD3D45, len(img), 0x103, 0)
    img[16:32] = b"Compressed ROMFS"
    struct.pack_into("<IIII", img, 32, 0, 0, 0, 0)
    img[48:64] = b"Compressed".ljust(16, b"\0")
    img[64:76] = inode(root)
    struct.pack_into("<I", img, 32, zlib.crc32(img))
    return bytes(shift) + bytes(img)


def with_links(tree, top=""):
    """Like flat, but with symbolic links"""
    out = []
    for n, v in tree.items():
        if isinstance(v, tuple):
            out.append(f"l {top}/{n} -> {v[1]}")
        elif isinstance(v, dict):
            out += [f"d {top}/{n}"] + with_links(v, f"{top}/{n}")
        else:
            out += flat({n: v}, top)
    return out


def test_minix_cramfs(tool, work):
    rnd = random.Random(11)
    noise = rnd.randbytes(700_000)
    tree = {"hello.txt": b"hello from the image\n", "empty": b"", "one": b"1" * 7168, "two": noise[:7169], "hole": bytes(300_000) + b"end",
            "big.bin": noise, "link": ("link", "sub/deep/x"), "sub": {"deep": {"x": b"x" * 5000}, "none": {}},
            "many": {f"f{i}": b"%d" % i for i in range(200)}}
    want = with_links(tree)
    huge = dict(tree, huge=bytes(67_500_000) + noise)   # needs the triple indirect zone
    small = {k: v for k, v in tree.items() if k not in ("big.bin", "many")}
    for name, t, options in (("v1-14", tree, (1, 14)), ("v1-30", tree, (1, 30)), ("v2-14", tree, (2, 14)), ("v2-30", huge, (2, 30)),
                             ("v3", tree, (3,)), ("v3-4k", tree, (3, 0, 4096))):
        path = f"{work}/{name}.minix"
        with open(path, "wb") as f:
            f.write(minix_image(t, *options))
        compare(f"minix {name}", strip_meta(dump(tool, "minix", path)), with_links(t))
        if shutil.which("grub-fstest"):
            for file, data in (("/big.bin", noise), ("/sub/deep/x", b"x" * 5000)):
                r = subprocess.run(["grub-fstest", path, "cat", file], stdout=subprocess.PIPE)
                if r.stdout != data:
                    raise AssertionError(f"GRUB reads something else from {path}: {file}")
        os.unlink(path)
    for name, options in (("v1", (1, 30)), ("v3", (3,))):
        path = f"{work}/fuzz-{name}.minix"
        with open(path, "wb") as f:
            f.write(minix_image(small, *options)[:512 << 10])
        img = bytearray(open(path, "rb").read())
        struct.pack_into("<I" if name == "v3" else "<H", img, 1024 + (20 if name == "v3" else 2), 512) # as many zones as are left
        with open(path, "wb") as f:
            f.write(img)
        compare(f"minix {name} small", strip_meta(dump(tool, "minix", path)), with_links(small))
        fuzz(tool, "minix", path, 1, 250)
    for shift in (0, 512):
        path = f"{work}/{shift}.cramfs"
        with open(path, "wb") as f:
            f.write(cramfs_image(tree, shift))
        compare(f"cramfs at {shift}", strip_meta(dump(tool, "cramfs", path)), want)
    path = f"{work}/fuzz.cramfs"
    with open(path, "wb") as f:
        f.write(cramfs_image(small))
    fuzz(tool, "cramfs", path, 1, 600)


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


def build_tool(work):
    tool = f"{work}/fshost"
    sh("bash", f"{HERE}/fshost/build.sh", tool)
    return tool


def host_part(work):
    tool = build_tool(work)
    src = f"{work}/src"
    make_tree(src, random.Random(1))
    test_iso(tool, work, src)
    test_squashfs(tool, work, src)
    test_exfat(tool, work)
    test_minix_cramfs(tool, work)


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


def helpers(vm):
    def listing(top, name):
        vm.run(LIST % (top, name, name), timeout=60)

    def same(a, b):
        vm.check(f"/usr/bin/diff /home/{a} /home/{b} ; echo RC=$? ; /usr/bin/wc -l /home/{a}", "RC=0", absent=("\n0 /",))

    def changes(top):
        vm.check(f"/bin/busybox ash /home/changes.sh {top} ; echo RC=$?", "RC=0", absent=("BAD", "not found"), timeout=90)

    return listing, same, changes


def vm_overlay(vm):
    """Lower and upper directory on FAT and tmpfs. /mnt has the squashfs image of the source tree."""
    listing, same, changes = helpers(vm)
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


def vm_exfat(vm):
    """Changes on an exFAT image; vm_part checks the image afterwards. /mnt has the source tree."""
    listing, same, changes = helpers(vm)
    vm.run("mkdir /ex ; mkdir /ov ; mkdir /run/up")
    vm.check("mount /home/vm.exfat /ex ; mount", "/ex exfat rw")
    vm.check("cat /ex/hello.txt /ex/HELLO.TXT", "exfat\nhello from exfat")
    vm.run("/usr/bin/cp -r /mnt /run/plain ; /usr/bin/rm -r /run/plain/many ; /usr/bin/cp -r /mnt/sizes /run/plain/many", timeout=60)
    vm.run("mkdir /ex/t ; /usr/bin/cp -r /run/plain/. /ex/t/", timeout=60)
    changes("/run/plain")
    listing("/run/plain", "plain.txt")
    changes("/ex/t")
    listing("/ex/t", "after.txt")
    same("plain.txt", "after.txt")
    vm.check("/bin/mv /home/patch /ex/moved ; /usr/bin/mv /ex/moved /home/patch ; /usr/bin/ls -l /home/patch", "12345")
    vm.check("umount /ex ; echo RC=$? ; mount /home/vm.exfat /ex ; echo RC=$?", "RC=0\n", absent=("RC=1",))
    listing("/ex/t", "after.txt")
    same("plain.txt", "after.txt")
    # As the upper layer of an overlay
    vm.check("mkdir /ex/up ; mount -t overlay -o lowerdir=/ex/t,upperdir=/ex/up none /ov ; echo RC=$?", "RC=0")
    vm.check("umount /ex", "busy")
    vm.run("echo new > /ov/shown ; /usr/bin/rm -r /ov/sizes ; mkdir /ov/sizes ; /usr/bin/mv /ov/hello.txt /ov/Hello2.txt")
    vm.check("cat /ov/shown ; ls /ov ; ls /ov/sizes", "new\n", "Hello2.txt", absent=("hello.txt", "s2048"))
    vm.check("umount /ov ; echo RC=$?", "RC=0")
    listing("/ex/t", "after.txt")
    same("plain.txt", "after.txt")
    vm.check("umount /ex ; echo RC=$?", "RC=0")
    vm.check("mount -r /home/vm.exfat /ex ; echo x > /ex/no ; rm /ex/hello.txt ; ls /ex ; mount", "hello.txt", "/ex exfat ro", absent=("\nno\n",))
    vm.check("umount /ex ; echo RC=$?", "RC=0")


def damaged(image, seed):
    rnd = random.Random(seed)
    img = bytearray(image)
    used = [i for i in range(len(img)) if img[i]]
    for _ in range(30):
        img[rnd.choice(used)] = rnd.choice((0, 255, rnd.randrange(256)))
    return bytes(img)


def run_vm(work, kind, body):
    """Boot with the images in work/vm on /home, run body(vm), and give the disk back in work/after"""
    from kernel_vm import KernelVM
    with open(f"{work}/vm/changes.sh", "w") as f:
        f.write(CHANGES)
    with open(f"{work}/vm/patch", "wb") as f:
        f.write(random.Random(9).randbytes(12345))
    with KernelVM({"/home/" + n: f"{work}/vm/{n}" for n in os.listdir(f"{work}/vm")}) as vm:
        vm.run("mkdir /mnt")
        body(vm)
        if "PAGE FAULT" in vm.console or "PANIC" in vm.console or "ASSERTION" in vm.console:
            raise AssertionError(vm.console[-3000:])
        vm.check("cat /proc/partitions", absent=("loop",))
        vm.poweroff()
        if kind:
            sh("mcopy", "-o", "-i", vm.disk, f"::/home/{kind}", f"{work}/after")


def vm_source(work):
    os.makedirs(f"{work}/vm")
    src = f"{work}/src"
    if not os.path.exists(src):
        make_tree(src, random.Random(1))
    write_sums(src, f"{work}/vm/sums")
    sh("mksquashfs", src, f"{work}/vm/vm.sqsh", "-comp", "gzip", "-quiet", "-no-progress")
    return src


def vm_part(work):
    src = vm_source(work)
    entries = len(describe(src)) + 1
    sh("xorriso", "-as", "mkisofs", "-quiet", "-R", "-rr_reloc_dir", "rr_moved", "-o", f"{work}/vm/vm.iso", src)
    make_small(f"{work}/small")
    tree = {"hello.txt": b"hello from exfat\n", "dir": {f"f{i}": b"%d\n" % i for i in range(40)}, "big": bytes(range(256)) * 300}
    images = {"vm.exfat": exfat_image(tree, 24 << 20), "vm.minix": minix_image(tree, 3), "vm.cramfs": cramfs_image(tree)}
    sh("mksquashfs", f"{work}/small", f"{work}/s.sqsh", "-comp", "gzip", "-quiet", "-no-progress", "-noI", "-noF")
    sh("xorriso", "-as", "mkisofs", "-quiet", "-R", "-o", f"{work}/s.iso", f"{work}/small")
    small = {"iso": open(f"{work}/s.iso", "rb").read(), "sqsh": open(f"{work}/s.sqsh", "rb").read(),
             "exfat": exfat_image(tree, 1 << 20, cluster=1024), "cramfs": images["vm.cramfs"], "minix": images["vm.minix"][:512 << 10]}
    bad = []
    for kind, image in small.items():
        for seed in range(4):
            bad.append(f"bad{seed}.{kind}")
            images[bad[-1]] = damaged(image, seed)
    for name, data in images.items():
        with open(f"{work}/vm/{name}", "wb") as f:
            f.write(data)

    def body(vm):
        # Moving files between file systems, changing the case, and removing trees on FAT
        vm.check("mkdir /home/d ; echo one > /home/d/foo ; /bin/mv /home/d/foo /home/d/Foo ; echo two > /home/d/two ; cat /home/d/FOO", "one\n")
        vm.check("/bin/mv /home/d/foo /run/foo ; /usr/bin/mv /run/foo /dev/shm/foo ; cat /dev/shm/foo ; /usr/bin/test -e /run/foo ; echo RC=$?", "one\n", "RC=1")
        vm.check("/usr/bin/test -e /home/d/foo ; echo RC=$?", "RC=1")
        vm.check("mkdir /home/d/s ; echo 3 > /home/d/3 ; echo 4 > /home/d/4 ; /usr/bin/rm -r /home/d ; echo RC=$?", "RC=0")
        vm_read_only(vm, "vm.iso", "iso9660", entries)
        for kind in ("minix", "cramfs"):
            vm.check(f"mount /home/vm.{kind} /mnt ; mount", f"/mnt {kind} ro")
            vm.check("cat /mnt/hello.txt /mnt/dir/f39 ; /usr/bin/sha256sum /mnt/big ; ls /mnt/dir | /usr/bin/wc -l",
                     "hello from exfat\n39\n", hashlib.sha256(tree["big"]).hexdigest(), "\n42\n")
            vm.check("umount /mnt ; echo RC=$?", "RC=0")
        for name in bad:
            vm.run(f"mount /home/{name} /mnt ; /usr/bin/find /mnt -type f -exec /usr/bin/sha256sum {{}} + > /dev/null ; echo x > /mnt/x ; rm /mnt/x")
            vm.check("umount /mnt ; echo still here", "still here", absent=("busy",))
        vm_read_only(vm, "vm.sqsh", "squashfs", entries)
        vm.check("mount /home/vm.sqsh /mnt ; echo RC=$?", "RC=0")
        vm_exfat(vm)
        vm.check("umount /mnt ; echo RC=$?", "RC=0")

    run_vm(work, "vm.exfat", body)
    print(f"  exfat image written by the VM: {len(exfat_check(work + '/after'))} files, all consistent")


def test_overlay(tool):
    for seed in range(1, 25):
        out = sh(tool, "overlay", seed, 1500)
        print("  " + out.strip())


def overlay_part(work):
    test_overlay(build_tool(work))
    vm_source(work)

    def body(vm):
        vm.check("mount /home/vm.sqsh /mnt ; echo RC=$?", "RC=0")
        vm_overlay(vm)
        vm.check("umount /mnt ; echo RC=$?", "RC=0")

    run_vm(work, None, body)


def main(parts):
    work = tempfile.mkdtemp(prefix="myos_fs_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
    try:
        if "host" in parts:
            host_part(work)
        if "vm" in parts:
            vm_part(work)
        if "overlay" in parts:
            overlay_part(work)
    finally:
        if os.environ.get("MYOS_KEEP"):
            print("kept", work)
        else:
            shutil.rmtree(work, ignore_errors=True)
    print("ALL FILE SYSTEM TESTS PASSED" if "overlay" not in parts else "ALL OVERLAY TESTS PASSED")


if __name__ == "__main__":
    main(sys.argv[1:] or ["host", "vm"])
