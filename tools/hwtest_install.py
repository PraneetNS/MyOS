#!/usr/bin/env python3
"""MyOS on a disk of its own, with MyFS as the root file system.

    hwtest_install.py            all of it
    hwtest_install.py NAME...    only these: virtio, nvme, ahci, uefi, install, cuts
"""

import concurrent.futures
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import SLOW, KernelVM, readable  # noqa: E402
from vm_expect import VMSession, kvm_available  # noqa: E402

OVMF = "/usr/share/ovmf/OVMF.fd"
DRIVES = {
    "virtio": ["-drive", "file={0},format=raw,if=virtio,cache=writeback"],
    "nvme": ["-drive", "if=none,id=r,file={0},format=raw,discard=unmap", "-device", "nvme,drive=r,serial=1"],
    "ahci": ["-device", "ahci,id=a", "-drive", "if=none,id=r,file={0},format=raw", "-device", "ide-hd,bus=a.0,drive=r"],
}


class DiskVM(KernelVM):
    """Starts from the disk: no CD, no kernel from outside"""

    def __init__(self, disk, kind, uefi=False, extra=(), mem="512"):
        self.work = tempfile.mkdtemp(prefix="myos_inst_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
        cmd = ["qemu-system-x86_64", "-m", mem, "-serial", "stdio", "-display", "none", "-no-reboot", "-monitor", "none", "-nic", "none",
               *(["-accel", "kvm", "-cpu", "host"] if kvm_available() else ["-cpu", "max"]),
               *(["-bios", OVMF] if uefi else []), *[x.format(disk) for x in DRIVES[kind]], *extra]
        self.log = os.path.join(self.work, "serial.log")
        self.vm = VMSession(cmd, log_path=self.log, echo=False)
        self.marks = 0


def healthy(vm):
    for word in ("PAGE FAULT", "PANIC", "ASSERTION", "wrong checksum", "could not be written", "Nothing more is written", "WARNING: mutex 'myfs'"):
        if word in vm.console:
            at = vm.console.index(word)
            raise AssertionError(f"{word} in the log:\n" + vm.console[max(0, at - 1000):at + 1500])


def host(*args):
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(f"{args}: {r.returncode}\n{(r.stdout + r.stderr)[-2000:]}")
    return r.stdout


class Images:
    def __init__(self, work):
        self.work, self.tool, self.base = work, f"{work}/myfs", f"{work}/base.img"
        host("bash", f"{HERE}/build_myfs_tool.sh", self.tool)
        host("bash", f"{HERE}/build_myfs_disk.sh", self.base, "1024", "--text")

    def copy(self, name):
        path = f"{self.work}/{name}.img"
        host("cp", "--sparse=always", self.base, path)
        return path

    def check(self, disk):
        """The MyFS in the third partition"""
        part = disk + ".p3"
        start = next(int(x.split()[1]) for x in host("sfdisk", "-l", "-o", "Device,Start", disk).splitlines() if x.startswith(disk + "3"))
        host("dd", f"if={disk}", f"of={part}", "bs=1M", f"skip={start // 2048}", "conv=sparse", "status=none")
        try:
            return host(self.tool, "check", part)
        finally:
            os.unlink(part)


def use(t, kind, uefi=False, name=None):
    """Programs, files that stay after a restart, and the disk is in order afterwards"""
    disk = t.copy(name or kind)
    with DiskVM(disk, kind, uefi) as vm:
        vm.check("mount", " / myfs rw")
        vm.check("uname -a ; python -c 'print(6*7)' ; lua -e 'print(6*8)'", "MyOS", "42", "48")
        vm.check("python3 -c 'import sqlite3, json; print(json.dumps(sqlite3.connect(\":memory:\").execute(\"select 7*7\").fetchone()))'", "[49]", timeout=60)
        vm.check("echo kept > /home/note ; /usr/bin/chown 5:6 /home/note ; /usr/bin/chmod 640 /home/note ; /usr/bin/stat -c '%u:%g-%a' /home/note", "5:6-640")
        vm.check("df / ; myfs snapshot / root first ; rm /home/demo.lua ; myfs info /", "first", "read-only")
        vm.check("tcc /home/hello.c -o /home/hello ; /home/hello ; echo RC=$?", "RC=0", timeout=60)
        healthy(vm)
        vm.poweroff()
    t.check(disk)
    with DiskVM(disk, kind, uefi) as vm:
        vm.check("cat /home/note ; /usr/bin/stat -c '%u:%g-%a' /home/note ; ls /home ; myfs scrub /", "kept", "5:6-640", "hello", " 0 damaged", absent=("demo.lua",), timeout=60)
        vm.check("myfs info /", "first")
        healthy(vm)
        vm.poweroff()
    t.check(disk)
    return f"{kind}{' with UEFI' if uefi else ''}"


def install(t):
    """From the running system, which is on a FAT disk, to an empty NVMe disk; then that disk alone"""
    disk = f"{t.work}/fresh.img"
    host("truncate", "-s", "1G", disk)
    small = f"{t.work}/small.img"
    host("truncate", "-s", "64M", small)
    extra = ["-drive", f"if=none,id=n1,file={disk},format=raw", "-device", "nvme,drive=n1,serial=1",
             "-drive", f"if=none,id=n2,file={small},format=raw", "-device", "nvme,drive=n2,serial=2"]
    kernel = os.path.join(HERE, "..", "isodir/boot/myos.bin") # the one of this build, in case disk.img is older
    with KernelVM({"/home/mine.txt": __file__, "/boot/myos.bin": kernel}, extra=extra) as vm:
        vm.check("myos-install /dev/nvme0n1 < /dev/null ; echo RC=$?", "nothing was changed", "RC=1")
        vm.check("myos-install -y /dev/nvme1n1 ; echo RC=$?", "too small", "RC=1")
        vm.check("myos-install -y /dev/vda ; echo RC=$?", "RC=1", absent=("is installed",))
        vm.check("agentctl create a --fs-read / --fs-write /home --exec / ; agentctl run 1 /bin/myos-install -y /dev/nvme0n1", absent=("is installed", "Copying"))
        began = time.time()
        vm.check("myos-install -y --text /dev/nvme0n1", "MyOS is installed on /dev/nvme0n1", timeout=100)
        took = time.time() - began
        healthy(vm)
        vm.poweroff()
    t.check(disk)
    for uefi in (False, True):
        with DiskVM(disk, "nvme", uefi) as vm:
            vm.check("mount", "/dev/nvme0n1p3 / myfs rw")
            vm.check("/usr/bin/wc -c /home/mine.txt ; python -c 'print(6*7)' ; /usr/bin/stat -c '%a' /bin/tcc", str(os.path.getsize(__file__)), "42", "755")
            vm.check("myos-install -y /dev/nvme0n1 ; echo RC=$?", "is in use", "RC=1")
            healthy(vm)
            vm.poweroff()
    t.check(disk)
    return f"install: {took:.0f} s in MyOS"


def cuts(t, count=6):
    """The power goes while the system writes to its own disk. It must start again, with everything that was synced"""
    disk = t.copy("cuts")
    rng = random.Random(4)
    for k in range(count):
        with DiskVM(disk, ("virtio", "nvme", "ahci")[k % 3]) as vm:
            if k:
                vm.check(f"cat /home/n{k - 1} ; /usr/bin/ls /home/d{k - 1} | wc -l", f"synced {k - 1}", "40")
            vm.run(f"mkdir /home/d{k} ; i=0")
            vm.run(f"/bin/ash -c 'for i in $(seq 40); do echo $i > /home/d{k}/$i; done' ; echo synced {k} > /home/n{k} ; sync", timeout=60)
            vm.vm.send_line("/bin/ash -c 'while :; do cp -r /usr/include /home/inc; mv /home/inc /home/inc2; rm -r /home/inc2; done'")
            time.sleep((0.5 + 2 * rng.random()) * SLOW)
            vm.vm.proc.kill()
            vm.vm.proc.wait()
            healthy(vm)
        t.check(disk)
    return f"cuts: {count} power cuts"


TESTS = {
    "install": install,
    "cuts": cuts,
    "virtio": lambda t: use(t, "virtio"),
    "nvme": lambda t: use(t, "nvme"),
    "ahci": lambda t: use(t, "ahci"),
    "uefi": lambda t: use(t, "nvme", True, "uefi"),
}


def main():
    names = sys.argv[1:] or list(TESTS)
    bad = 0
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        t = Images(work)
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for name, job in [(n, pool.submit(TESTS[n], t)) for n in names]:
                try:
                    print("passed:", job.result(), flush=True)
                except (AssertionError, OSError, StopIteration, ValueError) as e:
                    bad += 1
                    print(f"FAILED: {name}: {type(e).__name__}: {e}", flush=True)
    print(f"INSTALL TESTS FAILED: {bad}" if bad else "ALL INSTALL TESTS PASSED")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
