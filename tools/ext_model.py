"""A model of a file system tree, random operations on it, and images made with mke2fs. For hwtest_ext.py."""

import errno
import os
import random
import re
import subprocess
import zlib

MAX_LINK_TEXT = 511


def pattern(off, n, seed):
    """The data that ext_ops.c writes"""
    out = bytearray()
    while n > 0:
        base, skip = off >> 8, off & 255
        row = bytes((seed + (base * 256 + i) * 7 + base * 13) & 255 for i in range(skip, min(256, skip + n)))
        out += row
        off += len(row)
        n -= len(row)
    return bytes(out)


class Node:
    def __init__(self, kind, mode, text=None):
        self.kind, self.mode, self.links = kind, mode, 1
        self.data = bytearray()     # files
        self.children = {}          # directories
        self.text = text            # symbolic links

    def has_below(self, other):
        return self is other or any(c.kind == "d" and c.has_below(other) for c in self.children.values())


class Model:
    """Does what the driver should do. Results are 0, a count, or -errno."""

    def __init__(self):
        self.root = Node("d", 0o755)
        self.root.children["lost+found"] = Node("d", 0o700)
        self.held = {}

    def find(self, path):
        at = self.root
        for part in path.strip("/").split("/"):
            if part:
                if at.kind != "d":
                    raise OSError(errno.ENOTDIR, path)
                if part not in at.children:
                    raise OSError(errno.ENOENT, path)
                at = at.children[part]
        return at

    def parent(self, path):
        head, name = path.rsplit("/", 1)
        d = self.find(head)
        if d.kind != "d":
            raise OSError(errno.ENOTDIR, path)
        return d, name

    def add(self, path, node):
        d, name = self.parent(path)
        if name in d.children:
            raise OSError(errno.EEXIST, path)
        d.children[name] = node
        return 0

    @staticmethod
    def put(node, off, data):
        if off > len(node.data):
            node.data.extend(bytes(off - len(node.data)))
        node.data[off:off + len(data)] = data
        return len(data)

    def file(self, path):
        n = self.find(path)
        if n.kind == "d":
            raise OSError(errno.EISDIR, path)
        return n

    def run(self, line):
        op, *a = line.split()
        try:
            return getattr(self, "do_" + op)(*a)
        except OSError as e:
            return -e.errno

    def do_create(self, path, mode):
        return self.add(path, Node("f", int(mode, 8) & ~0o022))

    def do_mkdir(self, path, mode):
        return self.add(path, Node("d", int(mode, 8) & ~0o022))

    def do_symlink(self, text, path):
        return self.add(path, Node("l", 0o777, text))

    def do_write(self, path, off, n, seed):
        return self.put(self.file(path), int(off), pattern(int(off), int(n), int(seed)))

    def do_append(self, path, n, seed):
        f = self.file(path)
        return self.put(f, len(f.data), pattern(0, int(n), int(seed)))

    def do_trunc(self, path, n):
        f, n = self.file(path), int(n)
        f.data = f.data[:n] + bytes(max(0, n - len(f.data)))
        return 0

    def do_chmod(self, path, mode):
        self.find(path).mode = int(mode, 8)
        return 0

    def do_unlink(self, path):
        d, name = self.parent(path)
        n = self.find(path)
        if n.kind == "d":
            raise OSError(errno.EISDIR, path)
        n.links -= 1
        del d.children[name]
        return 0

    def do_rmdir(self, path):
        d, name = self.parent(path)
        n = self.find(path)
        if n.kind != "d":
            raise OSError(errno.ENOTDIR, path)
        if n.children:
            raise OSError(errno.ENOTEMPTY, path)
        del d.children[name]
        return 0

    def do_link(self, old, new):
        n = self.find(old)
        d, name = self.parent(new)
        if name in d.children:
            raise OSError(errno.EEXIST, new)
        if n.kind == "d":
            raise OSError(errno.EPERM, old)
        d.children[name] = n
        n.links += 1
        return 0

    def do_rename(self, old, new):
        d1, name1 = self.parent(old)
        d2, name2 = self.parent(new)
        n = self.find(old)
        if n.kind == "d" and n.has_below(d2):
            raise OSError(errno.EINVAL, new)
        v = d2.children.get(name2)
        if v is n:
            return 0
        if v:
            if n.kind == "d" and v.kind != "d":
                raise OSError(errno.ENOTDIR, new)
            if n.kind != "d" and v.kind == "d":
                raise OSError(errno.EISDIR, new)
            if v.children:
                raise OSError(errno.ENOTEMPTY, new)
            v.links -= 1
        del d1.children[name1]
        d2.children[name2] = n
        return 0

    def do_hold(self, slot, path):
        self.held[slot] = self.file(path)
        return 0

    def do_drop(self, slot):
        del self.held[slot]
        return 0

    def do_holdwrite(self, slot, off, n, seed):
        return self.put(self.held[slot], int(off), pattern(int(off), int(n), int(seed)))

    def do_holdread(self, slot, off, n):
        data = bytes(self.held[slot].data[int(off):int(off) + int(n)])
        return "H %08x" % zlib.crc32(data), len(data)

    def do_sync(self):
        return 0

    def do_tree(self, path):
        return self.lines(self.find(path), path if path != "/" else ""), 0

    def lines(self, d, at):
        out = []
        if d.kind != "d":
            return out
        for name in sorted(d.children, key=os.fsencode):
            n, path = d.children[name], at + "/" + name
            if n.kind == "d":
                links = 2 + sum(c.kind == "d" for c in n.children.values())
                out.append(f"T {path} {0o40000 | n.mode:o} {links} dir")
                out += self.lines(n, path)
            elif n.kind == "l":
                out.append(f"T {path} {0o120000 | n.mode:o} {n.links} link {n.text}")
            else:
                out.append(f"T {path} {0o100000 | n.mode:o} {n.links} {len(n.data)} {zlib.crc32(n.data):08x}")
        return out

    def expect(self, script):
        """What ext_ops prints for the script"""
        out = []
        for nr, line in enumerate(script, 1):
            rc = self.run(line)
            if isinstance(rc, tuple):
                extra, rc = rc
                out += extra if isinstance(extra, list) else [extra]
            out.append(f"{nr} {rc}")
        return out


NAMES = ["a", "b", "c", "dir", "file.txt", "with-a-name-of-some-length", "x" * 120, "y" * 255]


def random_ops(rng, count, bs, model, max_file=400000):
    """Random operations, most of them valid. They are applied to the model on the way."""
    script = []

    def walk(d, at, depth):
        found.append((at or "/", d))
        for name, n in d.children.items():
            if name != "lost+found":
                if n.kind == "d" and depth < 5:
                    walk(n, at + "/" + name, depth + 1)
                else:
                    found.append((at + "/" + name, n))

    def pick(kinds):
        c = [p for p, n in found if n.kind in kinds and p != "/"]
        return rng.choice(c) if c and rng.random() < 0.95 else new_path()

    def new_path():
        d = rng.choice([p for p, n in found if n.kind == "d" and len(p) < 500])
        return d.rstrip("/") + "/" + (rng.choice(NAMES) if rng.random() < 0.6 else f"n{rng.randrange(1000)}")

    def size():
        edge = rng.choice([0, 1, bs, 12 * bs, (12 + bs // 4) * bs, 3 * bs, 100, 5000])
        return min(max_file, max(0, edge + rng.choice([-1, 0, 0, 1, rng.randrange(3 * bs)])))

    while len(script) < count:
        found = []
        walk(model.root, "", 0)
        op = rng.choices(["create", "write", "append", "trunc", "mkdir", "rmdir", "unlink", "rename", "link", "symlink",
                          "chmod", "hold", "drop", "holdwrite", "holdread", "sync"],
                         [14, 18, 8, 9, 9, 5, 9, 12, 5, 5, 3, 3, 3, 3, 3, 1])[0]
        slot = str(rng.randrange(4))
        seed = rng.randrange(256)
        if op in ("create", "mkdir"):
            line = f"{op} {new_path() if rng.random() < 0.95 else pick('fdl')} {rng.choice(['0644', '0755', '0600', '0777'])}"
        elif op == "write":
            line = f"write {pick('f')} {size()} {rng.choice([1, 100, bs, bs * 3 + 7, rng.randrange(1, 70000)])} {seed}"
        elif op == "append":
            line = f"append {pick('f')} {rng.choice([10, bs, rng.randrange(1, 20000)])} {seed}"
        elif op == "trunc":
            line = f"trunc {pick('f')} {size()}"
        elif op == "rmdir":
            line = f"rmdir {pick('d') if rng.random() < 0.9 else pick('f')}"
        elif op == "unlink":
            line = f"unlink {pick('fl') if rng.random() < 0.95 else pick('d')}"
        elif op == "rename":
            line = f"rename {pick('fdl')} {new_path() if rng.random() < 0.6 else pick('fdl')}"
        elif op == "link":
            line = f"link {pick('fl')} {new_path()}"
        elif op == "symlink":
            line = f"symlink {'t' * rng.choice([1, 20, 59, 60, 61, 300, MAX_LINK_TEXT])} {new_path()}"
        elif op == "chmod":
            line = f"chmod {pick('fd')} {rng.choice(['0600', '0755', '04711', '01777'])}"
        elif op == "hold":
            if slot in model.held:
                continue
            line = f"hold {slot} {pick('f')}"
        elif op == "sync":
            line = "sync"
        else:
            if slot not in model.held:
                continue
            line = f"drop {slot}" if op == "drop" else f"{op} {slot} {size()} {rng.randrange(1, 9000)}" + (f" {seed}" if op == "holdwrite" else "")
        # Symbolic links would be followed by some calls; the model has no such thing
        args = line.split()
        if op in ("write", "append", "trunc", "hold", "chmod"):
            try:
                if model.find(args[2 if op == "hold" else 1]).kind == "l":
                    continue
            except OSError:
                pass
        if op == "rename":  # keep the tree within the depth and path length that ext_ops prints
            try:
                below = [x.split(" ")[1] for x in model.lines(model.find(args[1]), "")]
            except (OSError, AttributeError):
                below = []
            longest = max([len(x) for x in below], default=0) + len(args[2])
            if longest > 900 or max([x.count("/") for x in below], default=0) + args[2].count("/") > 10:
                continue
        script.append(line)
        model.run(line)
    for slot in list(model.held):
        script.append(f"drop {slot}")
        model.run(script[-1])
    return script


# ---- images ------------------------------------------------------------------


def sh(*cmd, ok=(0,), **kw):
    r = subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    text = r.stdout.decode(errors="replace")
    if ok is not None and r.returncode not in ok:
        raise AssertionError(f"{' '.join(map(str, cmd))}: exit status {r.returncode}\n{text[-3000:]}")
    return text


def mkfs(path, kbytes, *options, tree=None):
    """An empty or filled image. options as for mke2fs."""
    if os.path.exists(path):
        os.unlink(path)
    if "revision=0" in options and "-r option has been removed" not in subprocess.run(
            ["mke2fs", "-r", "0"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False).stdout:
        at = options.index("revision=0")  # e2fsprogs before 1.47.1 has another name for it
        options = (*options[:at - 1], "-r", "0", *options[at + 1:])
    cmd = ["mke2fs", "-q", "-F", *options]
    if tree:
        cmd += ["-d", tree]
    sh(*cmd, path, f"{kbytes}k")
    return path


def fsck(path):
    """Fails unless e2fsck finds nothing at all to repair"""
    text = sh("e2fsck", "-fn", path)
    if "WARNING" in text or "Fix?" in text or "? no" in text:
        raise AssertionError(text)


def host_model(top, unlock=False):
    """The model of a directory on this machine. unlock: give the owner access after the modes are known,
    because only root can read what nobody may read."""
    seen = {}

    def load(path):
        st = os.lstat(path)
        mode = st.st_mode & 0o7777
        if os.path.islink(path):
            return Node("l", mode, os.readlink(path))
        if unlock:
            os.chmod(path, mode | 0o700)
        if os.path.isdir(path):
            n = Node("d", mode)
            n.children = {name: load(os.path.join(path, name)) for name in os.listdir(path)}
            return n
        if st.st_ino not in seen:
            seen[st.st_ino] = Node("f", mode)
            seen[st.st_ino].links = 0
            with open(path, "rb") as f:
                seen[st.st_ino].data = bytearray(f.read())
        seen[st.st_ino].links += 1
        return seen[st.st_ino]

    m = Model()
    lost = m.root.children["lost+found"]
    m.root = load(top)
    m.root.children.setdefault("lost+found", lost)
    return m


def debugfs_lines(image, workdir):
    """The tree as e2fsprogs reads it. Its copy has no hard links: compare with without_links()."""
    top = os.path.join(workdir, "dump")
    sh("rm", "-rf", top)
    os.mkdir(top)
    text = sh("debugfs", "-R", f"rdump / {top}", image)
    # Only root can give files away. Owners are not compared.
    text = re.sub(r"(?m)^(rdump|dump_file): Operation not permitted while changing ownership of .*\n", "", text)
    if re.search(r"rdump: .*(corrupt|error|while)", text):
        raise AssertionError(text)
    m = host_model(top, unlock=True)
    return without_links(m.lines(m.root, ""))


def without_links(lines):
    out = []
    for x in lines:
        if x.startswith("T "):
            _, path, mode, _, rest = x.split(" ", 4)
            out.append(f"T {path} {int(mode, 8) & 0o170777:o} {rest}")  # rdump loses setuid and the like
    return out


def compare(got, want, what):
    if got == want:
        return
    for i in range(max(len(got), len(want))):
        g, w = got[i] if i < len(got) else None, want[i] if i < len(want) else None
        if g != w:
            raise AssertionError(f"{what}: line {i}: got\n  {g}\nexpected\n  {w}")


def sample_tree(top, seed, big=True):
    """Files around every boundary of the block mapping, links, and large directories"""
    rng = random.Random(seed)
    os.makedirs(top)
    sizes = [0, 1, 59, 60, 1023, 1024, 1025, 4095, 4096, 4097, 12 * 1024, 12 * 1024 + 1, 49152, 49153, 268 * 1024 + 5]
    if big:
        sizes.append(5_000_003)
    for s in sizes:
        with open(f"{top}/size{s}", "wb") as f:
            f.write(rng.randbytes(s))
    with open(f"{top}/sparse", "wb") as f:  # with holes at every level
        for at in (0, 40000, 300000, 1_100_000, 70_000_000 if big else 1_300_000):
            f.seek(at)
            f.write(rng.randbytes(3000))
    with open(f"{top}/fragments", "wb") as f:  # enough pieces for a tree of extents
        for i in range(700 if big else 40):
            f.seek(i * 8192)
            f.write(b"%4d" % i * 256)
    os.makedirs(f"{top}/d1/d2/d3/d4")
    with open(f"{top}/d1/d2/d3/d4/deep", "wb") as f:
        f.write(b"deep\n")
    os.link(f"{top}/size4097", f"{top}/d1/hard")
    os.symlink("d1/d2", f"{top}/fast")
    os.symlink("s" * 59, f"{top}/link59")
    os.symlink("s" * 60, f"{top}/link60")
    os.symlink("d1/" + "./" * 200 + "hard", f"{top}/slow")
    os.mkdir(f"{top}/many")
    for i in range(900):
        with open(f"{top}/many/entry-{i}-{'n' * (i % 40)}", "wb") as f:
            f.write(b"%d" % i if i % 50 == 0 else b"")
    for root, dirs, files in os.walk(top):
        for n in dirs:
            os.chmod(f"{root}/{n}", 0o755)
        for n in files:
            if not os.path.islink(f"{root}/{n}"):
                os.chmod(f"{root}/{n}", rng.choice([0o644, 0o600, 0o755]))
    try:  # attributes: in a block of their own if the inode has no room
        os.setxattr(f"{top}/size1023", "user.note", b"x" * 300)
        os.setxattr(f"{top}/size0", "user.note", b"y" * 300)
    except OSError:
        pass  # not every file system here has them


def damage(image, rng, count):
    """Change some numbers in the superblock, descriptors, inodes, block tables, extents and directories"""
    def le(at, n):
        return int.from_bytes(image[at:at + n], "little")

    sb = 1024
    bs = 1024 << le(sb + 24, 4)
    inode_size = le(sb + 88, 2) if le(sb + 76, 4) else 128
    desc_size = le(sb + 254, 2) if le(sb + 96, 4) & 0x80 else 32
    desc = (2 if bs == 1024 else 1) * bs
    groups = -(-le(sb + 4, 4) // le(sb + 32, 4))
    table = le(desc + 8, 4) * bs
    used = [i for i in [1] + list(range(10, le(sb + 40, 4))) if le(table + i * inode_size + 26, 2)]
    blocks = []
    for i in used:  # tables, extent blocks and directories: all blocks that an inode names first
        at = table + i * inode_size
        b = le(at + 60, 4) if le(at + 32, 4) & 0x80000 else le(at + 40, 4)
        ind = le(at + 88, 4)
        is_dir = le(at, 2) & 0xF000 == 0x4000
        blocks += [x for x in ((b if is_dir else 0), (0 if le(at + 32, 4) & 0x80000 else ind)) if 0 < x < len(image) // bs]
    for _ in range(count):
        kind = rng.choice(["super", "desc", "inode", "inode", "map", "map", "block", "block"])
        if kind == "super":
            at = sb + rng.choice([rng.randrange(0, 104), rng.randrange(0, 1024)])
        elif kind == "desc":
            at = desc + rng.randrange(groups * desc_size)
        elif kind == "inode":
            at = table + rng.choice(used) * inode_size + rng.randrange(inode_size)
        elif kind == "map":
            at = table + rng.choice(used) * inode_size + 40 + rng.randrange(60)
        else:
            at = rng.choice(blocks) * bs + rng.choice([rng.randrange(bs), rng.randrange(64)])
        how = rng.randrange(5)
        if how == 0:
            image[at] = rng.randrange(256)
        elif how == 1:
            image[at] ^= 1 << rng.randrange(8)
        else:
            at &= ~3
            image[at:at + 4] = rng.choice([0, 1, 2, 0xFFFFFFFF, 0x7FFFFFFF, rng.randrange(len(image) // bs), rng.getrandbits(32)]).to_bytes(4, "little")


DAMAGE_OPS = ["tree /", "create /new 0644", "write /new 0 30000 1", "write /size4097 4000 90000 2", "append /size60 100 1",
              "trunc /sparse 5000", "trunc /size49153 13000", "unlink /size274437", "rename /d1/d2 /many/moved", "mkdir /d1/x 0755",
              "link /size4096 /d1/l", "rmdir /d1/x", "unlink /fast", "rename /size1024 /size1025", "fill /many 3000",
              "unlink /sparse", "unlink /size49152", "tree /d1", "sync"]
