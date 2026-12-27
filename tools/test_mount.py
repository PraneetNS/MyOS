#!/usr/bin/env python3
"""Block layer and mount(2): loop devices, partitions, romfs, busy checks, damaged images."""

import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402


def romfs(tree, name=b"test"):
    """Build a romfs image. tree: {name: bytes | dict | ("link", target)}"""
    img = bytearray(b"-rom1fs-" + bytes(8) + (name + b"\0").ljust(16, b"\0"))

    def add(items):
        first, prev = 0, None
        for n, v in items.items():
            at = len(img)
            first = first or at
            if prev is not None:
                struct.pack_into(">I", img, prev, at | (img[prev + 3] & 15))
            kind = 1 if isinstance(v, dict) else 3 if isinstance(v, tuple) else 2
            data = b"" if kind == 1 else v[1].encode() if kind == 3 else v
            raw = n.encode() + b"\0"
            img.extend(struct.pack(">IIII", kind, 0, len(data), 0) + raw.ljust((len(raw) + 15) & ~15, b"\0"))
            img.extend(data.ljust((len(data) + 15) & ~15, b"\0"))
            prev = at
            if kind == 1:
                struct.pack_into(">I", img, at + 4, add(v))
        return first

    add(tree)
    struct.pack_into(">I", img, 8, len(img))
    return bytes(img.ljust((len(img) + 1023) & ~1023, b"\0"))


def main():
    big = bytes((i * 7 + i // 251) & 0xFF for i in range(70000))
    fs = romfs({"hello.txt": b"hello from romfs\n", "sub": {"deep": {"file": b"deep file\n"}},
                "link": ("link", "sub/deep/file"), "big.bin": big})
    sectors = len(fs) // 512
    mbr = bytearray(512)
    struct.pack_into("<BBBBBBBBII", mbr, 446, 0, 0, 0, 0, 0x83, 0, 0, 0, 8, sectors)
    mbr[510:512] = b"\x55\xAA"
    parted = bytes(mbr) + bytes(7 * 512) + fs
    looped = bytearray(fs)
    first = 32
    struct.pack_into(">I", looped, first, first | 2) # the first entry points to itself
    huge = bytearray(fs)
    struct.pack_into(">I", huge, first + 8, 0xFFFFFFF0)

    with tempfile.TemporaryDirectory() as tmp:
        files = {}
        for n, data in {"rom.img": fs, "parts.img": parted, "looped.img": looped, "huge.img": huge,
                        "junk.img": os.urandom(4096), "big.bin": big}.items():
            path = os.path.join(tmp, n)
            with open(path, "wb") as f:
                f.write(data)
            files["/home/" + n] = path
        with KernelVM(files) as vm:
            vm.check("cat /proc/filesystems", "romfs", "nodev\ttmpfs")
            vm.check("cat /proc/partitions", "vda")
            vm.run("mkdir /mnt ; mkdir /mnt/a ; mkdir /mnt/b")
            vm.check("mount /home/rom.img /mnt/a ; mount", "/home/rom.img /mnt/a romfs ro")
            vm.check("ls /mnt/a", "hello.txt", "sub", "big.bin")
            vm.check("cat /mnt/a/hello.txt", "hello from romfs")
            vm.check("cat /mnt/a/link", "deep file")
            vm.check("/usr/bin/cmp /mnt/a/big.bin /home/big.bin ; echo RC=$?", "RC=0")
            vm.run("echo x > /mnt/a/new")
            vm.check("ls /mnt/a", "hello.txt", absent=("new",))
            vm.check("cd /mnt/a/sub ; umount /mnt/a ; cd /", "busy")
            vm.check("mount /home/rom.img /mnt/a", "busy")
            vm.run("umount /mnt/a")
            vm.check("ls /mnt/a", absent=("hello.txt",))
            vm.check("mount", "/proc procfs", absent=("romfs",))
            vm.check("umount /mnt/a", "not a mounted")
            vm.check("mount /home/junk.img /mnt/a", "unknown or damaged")
            vm.check("mount /home/nothing /mnt/a", "No such file")
            vm.check("mount /dev/none /mnt/a", "no such disk")
            # Damaged images must fail cleanly, not hang or crash
            vm.check("mount /home/looped.img /mnt/a ; ls /mnt/a > /tmp/x ; cat /mnt/a/none", "none")
            vm.run("umount /mnt/a")
            vm.check("mount /home/huge.img /mnt/a ; cat /mnt/a/hello.txt", absent=("hello from",))
            vm.run("umount /mnt/a")
            # Agents may not mount
            vm.run("agentctl create m --fs-read / --exec /bin")
            vm.run("agentctl run 1 /bin/mount.elf /home/rom.img /mnt/b")
            if ": mount (165)" not in vm.run("cat /proc/agents/log"):
                raise AssertionError("no audit entry for the denied mount")
            vm.check("mount", absent=("romfs",))
            for _ in range(5):
                vm.check("mount /home/rom.img /mnt/a ; cat /mnt/a/hello.txt ; umount /mnt/a", "hello from romfs")
            vm.check("cat /proc/partitions", absent=("loop",))
            if "PAGE FAULT" in vm.console or "PANIC" in vm.console:
                raise AssertionError(vm.console[-3000:])
            vm.poweroff()

        # A partitioned disk on a second controller-independent path: loop on the host side
        path = files["/home/parts.img"]
        with KernelVM({"/home/parts.img": path}) as vm:
            vm.run("mkdir /mnt")
            vm.check("mount /home/parts.img /mnt", "unknown or damaged") # the table is no file system
            vm.poweroff()
    print("ALL MOUNT TESTS PASSED")


if __name__ == "__main__":
    main()
