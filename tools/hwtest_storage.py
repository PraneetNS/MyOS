#!/usr/bin/env python3
"""Storage drivers: AHCI, NVMe and SD cards. Partition tables, raw I/O checked from the host, errors, booting."""

import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402
from test_mount import romfs  # noqa: E402
from vm_expect import VMSession, build_qemu_cmd  # noqa: E402

MB = 1 << 20
CONTROLLERS = {
    "ahci": ["-device", "ahci,id=ahci0"],
    "sd": ["-device", "sdhci-pci,id=sdhci0"],
}


def md5(data):
    return hashlib.md5(data).hexdigest()


def pattern(seed, size):
    """Reproducible bytes in which every sector is different"""
    out = bytearray()
    for n in range(size // 512):
        out += struct.pack("<II", seed, n) + bytes((seed * 31 + n * 7 + i) & 0xFF for i in range(504))
    return bytes(out)


def mbr_disk(path, size, parts):
    """parts: (first sector, sectors, type)"""
    img = bytearray(512)
    for i, (first, count, kind) in enumerate(parts):
        struct.pack_into("<B3xB3xII", img, 446 + i * 16, 0, kind, first, count)
    img[510:512] = b"\x55\xAA"
    with open(path, "wb") as f:
        f.write(img)
        f.truncate(size)


def gpt_disk(path, size, parts):
    """parts: (first sector, last sector)"""
    sectors = size // 512
    table = bytearray(128 * 128)
    for i, (first, last) in enumerate(parts):
        name = f"part{i + 1}".encode("utf-16-le").ljust(72, b"\0")
        table[i * 128:i * 128 + 128] = (uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
                                        + uuid.uuid4().bytes_le + struct.pack("<QQQ", first, last, 0) + name)

    def header(me, other, at):
        h = bytearray(struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, me, other, 34, sectors - 34,
                                  uuid.uuid4().bytes_le, at, 128, 128, zlib.crc32(table)))
        struct.pack_into("<I", h, 16, zlib.crc32(h))
        return bytes(h).ljust(512, b"\0")

    mbr_disk(path, size, [(1, sectors - 1, 0xEE)])
    with open(path, "r+b") as f:
        f.seek(512)
        f.write(header(1, sectors - 1, 2) + table)
        f.seek((sectors - 33) * 512)
        f.write(bytes(table) + header(sectors - 1, 1, sectors - 33))


def put(path, offset, data):
    with open(path, "r+b") as f:
        f.seek(offset)
        f.write(data)


def get(path, offset, size):
    with open(path, "rb") as f:
        f.seek(offset)
        return f.read(size)


def drive(name, path, *options):
    return ["-drive", ",".join([f"if=none,id={name},file={path},format=raw", *options])]


def healthy(vm):
    for bad in ("PAGE FAULT", "PANIC", "timed out", "no longer responds"):
        if bad in vm.console:
            raise AssertionError(f"{bad} in the console:\n" + vm.console[-3000:])


def test_many_disks(tmp):
    """All controllers at once: detection, partitions, raw I/O in both directions, romfs, persistence"""
    p = {n: os.path.join(tmp, n + ".img") for n in ("sda", "sdb", "sr0", "nvme0", "nvme1", "nvme2", "sd", "data")}
    fs = romfs({"hello.txt": b"hello from a disk\n", "big.bin": pattern(9, 70 * 1024)})
    first = pattern(1, MB)
    fresh = pattern(2, MB)

    mbr_disk(p["sda"], 32 * MB, [(2048, 2048, 0x83), (4096, 16384, 0x83), (40960, 16384, 0x05)])
    logical = bytearray(512)
    struct.pack_into("<B3xB3xII", logical, 446, 0, 0x83, 2048, 4096)
    logical[510:512] = b"\x55\xAA"
    put(p["sda"], 40960 * 512, logical)
    put(p["sda"], 4096 * 512, first)
    with open(p["sdb"], "wb") as f:
        f.truncate(3 * MB + 5 * 512)                # the last page is short
    put(p["sdb"], 3 * MB, pattern(3, 5 * 512))
    with open(p["sr0"], "wb") as f:                 # a disc with a romfs, 2048-byte sectors
        f.write(fs.ljust((len(fs) + 2047) & ~2047, b"\0"))
    gpt_disk(p["nvme0"], 32 * MB, [(2048, 4095), (4096, 20479)])
    put(p["nvme0"], 2048 * 512, fs)
    for n, size in (("nvme1", 16 * MB), ("nvme2", 8 * MB), ("sd", 8 * MB)):
        with open(p[n], "wb") as f:
            f.truncate(size)
        put(p[n], 5 * MB, first)
    with open(p["data"], "wb") as f:
        f.write(fresh)

    extra = [*CONTROLLERS["ahci"], *CONTROLLERS["sd"]]
    for name, bus in (("sda", 0), ("sdb", 1)):
        extra += drive(name, p[name]) + ["-device", f"ide-hd,drive={name},bus=ahci0.{bus}"]
    extra += drive("sr0", p["sr0"], "media=cdrom") + ["-device", "ide-cd,drive=sr0,bus=ahci0.3"]
    extra += drive("nvme0", p["nvme0"]) + ["-device", "nvme,serial=a,drive=nvme0"]
    # The second controller has two namespaces, one with 4 KB blocks, and takes 16 KB per request
    extra += ["-device", "nvme,serial=b,id=nv1,mdts=2"]
    extra += drive("nvme1", p["nvme1"]) + ["-device", "nvme-ns,drive=nvme1,bus=nv1,nsid=1"]
    extra += drive("nvme2", p["nvme2"]) + ["-device", "nvme-ns,drive=nvme2,bus=nv1,nsid=3,"
                                           "logical_block_size=4096,physical_block_size=4096"]
    extra += drive("sd", p["sd"]) + ["-device", "sd-card,drive=sd,bus=sd-bus"]

    disks = ("sdb", "sda2", "nvme0n1p2", "nvme1n1", "nvme1n3", "mmcblk0")
    with KernelVM({"/home/fresh.bin": p["data"]}, extra=extra) as vm:
        out = vm.check("cat /proc/partitions", "vda", "sda", "sda1", "sda2", "sda5", "sdb", "sr0", "nvme0n1p1",
                       "nvme0n1p2", "nvme1n1", "nvme1n3", "mmcblk0")
        sizes = {f[3]: int(f[2]) for f in (line.split() for line in out.splitlines()) if len(f) == 4 and f[2].isdigit()}
        want = {"sda": 32768, "sda1": 1024, "sda2": 8192, "sda5": 2048, "sdb": 3074, "sr0": os.path.getsize(p["sr0"]) // 1024,
                "nvme0n1": 32768, "nvme0n1p1": 1024, "nvme0n1p2": 8192, "nvme1n1": 16384, "nvme1n3": 8192, "mmcblk0": 8192}
        for name, kb in want.items():
            if sizes.get(name) != kb:
                raise AssertionError(f"size of {name}: {sizes.get(name)} KB instead of {kb}\n{out}")

        vm.run("mkdir /mnt ; mkdir /mnt/a ; mkdir /mnt/b")
        vm.check("mount /dev/nvme0n1p1 /mnt/a ; mount /dev/sr0 /mnt/b ; mount", "/dev/nvme0n1p1 /mnt/a romfs ro",
                 "/dev/sr0 /mnt/b romfs ro")
        vm.check("cat /mnt/a/hello.txt", "hello from a disk")
        vm.check("/usr/bin/cmp /mnt/a/big.bin /mnt/b/big.bin ; echo RC=$?", "RC=0")
        vm.run("umount /mnt/a ; umount /mnt/b")

        # Reads: data that the host wrote
        for name, skip in (("sda2", 0), ("nvme1n1", 80), ("nvme1n3", 80), ("mmcblk0", 80)):
            vm.check(f"/usr/bin/dd if=/dev/{name} bs=65536 skip={skip} count=16 | /usr/bin/md5sum", md5(first))
        vm.check("/usr/bin/dd if=/dev/sdb bs=512 skip=6144 | /usr/bin/md5sum", md5(pattern(3, 5 * 512)))

        # Writes: whole pages, and single sectors that need the rest of their page read first
        for name in disks:
            vm.run(f"/usr/bin/dd if=/home/fresh.bin of=/dev/{name} bs=65536 seek=16 conv=notrunc")
            vm.run(f"/usr/bin/dd if=/home/fresh.bin of=/dev/{name} bs=512 seek=1003 count=3 conv=notrunc")
        vm.check("/usr/bin/dd if=/home/fresh.bin of=/dev/sr0 bs=512 count=1 conv=notrunc ; echo RC=$?", absent=("RC=0",))
        # Several disks at the same time from several processes
        for name in ("nvme1n1", "sda1", "mmcblk0"):
            vm.vm.send_line(f"/usr/bin/md5sum /dev/{name} > /tmp/{name} &")
        vm.run("/usr/bin/md5sum /dev/sda /dev/nvme0n1 > /tmp/front", timeout=60)
        for _ in range(60):
            out = vm.run("cat /tmp/front /tmp/nvme1n1 /tmp/sda1 /tmp/mmcblk0")
            if len(re.findall(r"^[0-9a-f]{32}  /dev/", out, re.M)) >= 5:
                break
            time.sleep(0.5)
        parallel = out
        vm.run("sync")
        healthy(vm)
        vm.poweroff()

    # Nothing was written after the checksums were made, so the images must match them
    for name, data in (("nvme1n1", get(p["nvme1"], 0, 16 * MB)), ("sda1", get(p["sda"], MB, MB)), ("sda", get(p["sda"], 0, 32 * MB)),
                       ("mmcblk0", get(p["sd"], 0, 8 * MB)), ("nvme0n1", get(p["nvme0"], 0, 32 * MB))):
        if f"{md5(data)}  /dev/{name}" not in parallel:
            raise AssertionError(f"parallel reads: wrong checksum for {name}:\n{parallel}")

    starts = {"sda2": ("sda", 4096), "sdb": ("sdb", 0), "nvme0n1p2": ("nvme0", 4096), "nvme1n1": ("nvme1", 0),
              "nvme1n3": ("nvme2", 0), "mmcblk0": ("sd", 0)}
    for name in disks:
        image, start = starts[name]
        if get(p[image], start * 512 + MB, MB) != fresh:
            raise AssertionError(f"{name}: the image does not have the written megabyte")
        if get(p[image], (start + 1003) * 512, 1536) != fresh[:1536]:
            raise AssertionError(f"{name}: the image does not have the written sectors")
    if get(p["sda"], 4096 * 512, 1003 * 512) != first[:1003 * 512]:
        raise AssertionError("sda2: sectors next to the written ones changed")
    if get(p["sda"], 40960 * 512, 512) != bytes(logical):
        raise AssertionError("sda: another partition changed")

    with KernelVM(extra=extra) as vm: # still there after a restart
        for name in disks:
            vm.check(f"/usr/bin/dd if=/dev/{name} bs=65536 skip=16 count=16 | /usr/bin/md5sum", md5(fresh))
        vm.poweroff()


def test_large_disk(tmp):
    """Positions behind 4 GB must not start again at 0"""
    path = os.path.join(tmp, "large.img")
    with open(path, "wb") as f:                     # takes no space where nothing is written
        f.truncate(6 << 30)
    put(path, 1 << 30, b"LOW-1GB!")
    put(path, 5 << 30, b"HIGH-5GB")
    with KernelVM(extra=drive("large", path) + ["-device", "nvme,serial=a,drive=large"]) as vm:
        vm.check("blktest large /dev/nvme0n1", "BLKTEST_LARGE_OK", timeout=60)
        healthy(vm)
        vm.poweroff()
    for at, want in ((5 << 30, b"HIGH-5GB"), ((5 << 30) + 100, b"written"), ((4 << 30) - 3, b"border"),
                     (1 << 30, b"LOW-1GB!"), ((1 << 30) + 100, bytes(7)), (0, bytes(8))):
        if get(path, at, len(want)) != want:
            raise AssertionError(f"wrong data on the disk at {at}: {get(path, at, len(want))}")


def test_errors(tmp):
    """Bad sectors: an I/O error for the reader, and the disk works afterwards"""
    path = {n: os.path.join(tmp, "bad_" + n) for n in ("sata", "nvme", "conf")}
    good = pattern(5, MB)
    for n in ("sata", "nvme"):
        with open(path[n], "wb") as f:
            f.truncate(8 * MB)
        put(path[n], 2 * MB, good)
    with open(path["conf"], "w") as f:
        f.write('[inject-error]\nevent = "read_aio"\nerrno = "5"\nsector = "2048"\n')

    def bad(name):
        return ["-drive", f"if=none,id={name},format=raw,file.driver=blkdebug,file.config={path['conf']},"
                f"file.image.driver=file,file.image.filename={path[name]}"]

    extra = [*CONTROLLERS["ahci"], *bad("sata"), "-device", "ide-hd,drive=sata,bus=ahci0.0",
             "-device", "ide-cd,bus=ahci0.1", # no disc
             *bad("nvme"), "-device", "nvme,serial=a,drive=nvme"]
    with KernelVM(extra=extra) as vm:
        vm.check("cat /proc/partitions", "sda", "nvme0n1", absent=("sr0",))
        for name in ("sda", "nvme0n1"):
            for _ in range(3):
                vm.check(f"/usr/bin/dd if=/dev/{name} of=/tmp/r bs=4096 skip=256 count=1 ; echo RC=$?", "RC=1")
                vm.check(f"/usr/bin/dd if=/dev/{name} bs=65536 skip=32 count=16 | /usr/bin/md5sum", md5(good))
        healthy(vm)
        vm.poweroff()


def boot(disk, hardware, iso=None, machine=()):
    """Like KernelVM, but the image is the only disk and has the given controller"""
    cmd = build_qemu_cmd(disk=disk, iso=iso or os.path.join(ROOT, "myos.iso"), extra=[*machine, *hardware])
    at = cmd.index("virtio-blk-pci,drive=d0")
    del cmd[at - 1:at + 1]
    vm = KernelVM.__new__(KernelVM)
    vm.work = tempfile.mkdtemp(prefix="myos_kvm_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
    vm.log = os.path.join(vm.work, "serial.log")
    vm.vm = VMSession(cmd, log_path=vm.log, echo=False)
    vm.marks = 0
    return vm


def test_timeouts(tmp):
    """Requests that take too long: an error, and the disk works afterwards. Slow, so it runs only by name."""
    good = pattern(6, MB)
    extra = [*CONTROLLERS["ahci"]]
    for name, device in (("sata", "ide-hd,drive=sata,bus=ahci0.0"), ("nvme", "nvme,serial=a,drive=nvme")):
        path = os.path.join(tmp, name)
        with open(path, "wb") as f:
            f.truncate(8 * MB)
        put(path, 0, good)
        # Two seconds' worth of requests at once, then 100 bytes per second
        extra += drive(name, path, "throttling.bps-total=100", "throttling.bps-total-max=100000") + ["-device", device]
    sock = os.path.join(tmp, "qmp")
    extra += ["-qmp", f"unix:{sock},server,nowait"]
    with KernelVM(extra=extra) as vm:
        for name in ("sda", "nvme0n1"):
            vm.check(f"/usr/bin/dd if=/dev/{name} of=/tmp/r bs=65536 count=16 ; echo RC=$?", "timed out", "I/O error", "RC=1", timeout=60)
        with socket.socket(socket.AF_UNIX) as s: # full speed again
            s.connect(sock)
            f = s.makefile("rw")
            f.readline()
            off = {"bps": 10**9, **{k: 0 for k in ("bps_rd", "bps_wr", "iops", "iops_rd", "iops_wr")}}
            for cmd in ({"execute": "qmp_capabilities"}, *[{"execute": "block_set_io_throttle", "arguments": {"device": d, **off}}
                                                           for d in ("sata", "nvme")]):
                f.write(json.dumps(cmd) + "\n")
                f.flush()
                reply = json.loads(f.readline())
                while "event" in reply:
                    reply = json.loads(f.readline())
                if "return" not in reply:
                    raise AssertionError(reply)
        for name in ("sda", "nvme0n1"):
            vm.check(f"/usr/bin/dd if=/dev/{name} bs=65536 count=16 | /usr/bin/md5sum", md5(good))
        if "no longer responds" in vm.console:
            raise AssertionError(vm.console[-3000:])
        print("   ", *[line for line in vm.console.splitlines() if "[ahci]" in line or "[nvme]" in line], sep="\n    ")
        vm.vm.poweroff(timeout=60)


def test_boot(tmp):
    """The root file system on every kind of disk: write a file, restart, read it, check the image"""
    disk = os.path.join(tmp, "root.img")
    subprocess.run(["cp", "--sparse=always", os.path.join(ROOT, "disk.img"), disk], check=True)
    data = os.path.join(tmp, "blob")
    with open(data, "wb") as f:
        f.write(pattern(7, 3 * MB))
    subprocess.run(["mcopy", "-o", "-i", disk, data, "::/home/blob"], check=True)
    kinds = {
        "nvme0n1": ["-device", "nvme,serial=root,drive=d0"],
        "sda": [*CONTROLLERS["ahci"], "-device", "ide-hd,drive=d0,bus=ahci0.0"],
        "mmcblk0": [*CONTROLLERS["sd"], "-device", "sd-card,drive=d0,bus=sd-bus"],
    }
    for name, hardware in kinds.items():
        # The AHCI case runs on a q35 board, where the boot CD is on a second AHCI controller
        with boot(disk, hardware, machine=["-M", "q35"] if name == "sda" else []) as vm:
            if f"Root disk: {name}" not in vm.console:
                raise AssertionError(f"wrong root disk:\n{vm.console[:6000]}")
            vm.check("cat /proc/partitions", name, absent=("hda", "vda"))
            vm.run(f"/usr/bin/cp /home/blob /home/{name}.new ; echo written on {name} > /home/{name}.txt ; sync")
            vm.check(f"/usr/bin/cmp /home/blob /home/{name}.new ; echo RC=$?", "RC=0")
            # Raw writes would bypass the cache of the root file system
            vm.check(f"/usr/bin/dd if=/home/blob of=/dev/{name} bs=512 count=1 conv=notrunc ; echo RC=$?", absent=("RC=0",))
            healthy(vm)
            vm.poweroff()
        for at, text in ((f"{name}.txt", f"written on {name}\n".encode()), (f"{name}.new", pattern(7, 3 * MB))):
            out = subprocess.run(["mtype", "-i", disk, "::/home/" + at], check=True, capture_output=True).stdout
            if out != text:
                raise AssertionError(f"{at} is wrong in the image")

    subprocess.run(["fsck.fat", "-n", disk], check=True, capture_output=True)

    # The usual layout of a PC: a FAT boot partition of something else, then the root, then more
    esp, root_sectors = 8192, os.path.getsize(disk) // 512
    parted = os.path.join(tmp, "parted.img")
    third = 2048 + esp + root_sectors
    gpt_disk(parted, (third + 8192) * 512, [(2048, 2047 + esp), (2048 + esp, third - 1), (third, third + 4095)])
    small = os.path.join(tmp, "esp.img")
    with open(small, "wb") as f:
        f.truncate(esp * 512)
    subprocess.run(["mkfs.fat", "-n", "EFI", small], check=True, capture_output=True)
    put(parted, 2048 * 512, get(small, 0, esp * 512))
    subprocess.run(["dd", f"if={disk}", f"of={parted}", "bs=1M", f"seek={(2048 + esp) // 2048}", "conv=notrunc,sparse"],
                   check=True, capture_output=True)
    before = get(parted, 2048 * 512, esp * 512)
    hardware = [*drive("p", parted), *CONTROLLERS["ahci"], "-device", "ide-hd,drive=p,bus=ahci0.0", *kinds["nvme0n1"]]
    with boot(disk, hardware) as vm:
        if "Root disk: sda2" not in vm.console:
            raise AssertionError(f"wrong root disk:\n{vm.console[:6000]}")
        vm.check("cat /home/nvme0n1.txt /home/sda.txt /home/mmcblk0.txt", *[f"written on {n}" for n in kinds])
        vm.run("echo partition > /home/where.txt")
        vm.run("/usr/bin/dd if=/home/blob of=/dev/sda3 bs=65536 count=16 conv=notrunc") # others stay writable
        vm.check("/usr/bin/dd if=/home/blob of=/dev/sda2 bs=512 count=1 conv=notrunc ; echo RC=$?", absent=("RC=0",))
        healthy(vm)
        vm.poweroff()
    if get(parted, third * 512, MB) != pattern(7, MB):
        raise AssertionError("sda3: the image does not have the written megabyte")
    if get(parted, 2048 * 512, esp * 512) != before:
        raise AssertionError("the boot partition changed")

    # The same machine with root= on the kernel command line
    tree = os.path.join(tmp, "iso")
    shutil.copytree(os.path.join(ROOT, "isodir"), tree)
    cfg = os.path.join(tree, "boot/grub/grub.cfg")
    with open(cfg) as f:
        text = f.read()
    with open(cfg, "w") as f:
        f.write(text.replace("mode=text", "mode=text root=/dev/nvme0n1", 1))
    iso = os.path.join(tmp, "root.iso")
    subprocess.run(["grub-mkrescue", "-o", iso, tree], check=True, capture_output=True)
    with boot(disk, hardware, iso) as vm:
        if "Root disk: nvme0n1" not in vm.console:
            raise AssertionError(f"wrong root disk:\n{vm.console[:6000]}")
        vm.check("ls /home", "nvme0n1.txt", absent=("where.txt",))
        vm.poweroff()


def test_ata(tmp):
    """A disk on the legacy ATA ports is still preferred"""
    disk, other = os.path.join(tmp, "root.img"), os.path.join(tmp, "other.img")
    subprocess.run(["cp", "--sparse=always", os.path.join(ROOT, "disk.img"), disk], check=True)
    mbr_disk(other, 8 * MB, [(2048, 2048, 0x83)])
    with boot(disk, ["-device", "ide-hd,drive=d0,bus=ide.0,unit=0", *drive("n", other), "-device", "nvme,serial=a,drive=n"]) as vm:
        if "Active block driver: ata-pio" not in vm.console:
            raise AssertionError(f"wrong root disk:\n{vm.console[:6000]}")
        vm.check("cat /proc/partitions", "hda", "nvme0n1p1")
        vm.poweroff()

    # A disk that needs more than a second per sector, as on a busy host: late, but the right data
    sock = os.path.join(tmp, "monitor")
    places = (300 * MB, 301 * MB)
    for n, at in enumerate(places):
        put(disk, at, pattern(20 + n, 4096))
    with boot(disk, ["-device", "ide-hd,drive=d0,bus=ide.0,unit=0", "-monitor", f"unix:{sock},server,nowait"]) as vm:
        read = "/usr/bin/dd if=/dev/hda bs=4096 count=1 skip={} | /usr/bin/md5sum"
        vm.run(read.format(200 * MB // 4096)) # the programs are in memory now
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(sock)
            s.sendall(b"block_set_io_throttle d0 400 0 0 0 0 0\n")
            time.sleep(0.5)
            for n, at in enumerate(places):
                vm.check(read.format(at // 4096), md5(pattern(20 + n, 4096)), timeout=60)
            s.sendall(b"block_set_io_throttle d0 0 0 0 0 0 0\n")
            time.sleep(0.5)
        healthy(vm)
        vm.poweroff()


def run(names):
    for name in names:
        tmp = tempfile.mkdtemp(prefix="myos_storage_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
        try:
            globals()[name](tmp)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        print(f"  {name} ok", flush=True)


def main():
    if sys.argv[1:]:
        run(sys.argv[1:])
    else: # two virtual machines at a time
        with concurrent.futures.ProcessPoolExecutor(2) as pool:
            for job in [pool.submit(run, names) for names in (["test_boot", "test_large_disk"], ["test_many_disks", "test_errors", "test_ata"])]:
                job.result()
    print("ALL STORAGE TESTS PASSED")


if __name__ == "__main__":
    main()
