#!/usr/bin/env python3
"""
Run bench.c in MyOS and in Alpine Linux on the same virtual machine, and keep every sample.

    run.py [--guests myos,linux,linux-default] [--out DIR] [--tcg] [--only name,name] [--label TEXT]

linux:          mitigations=off, because MyOS has no mitigations for processor bugs either
linux-default:  as Alpine starts it

Both guests get the same QEMU options, the same disk image (FAT32) and the same program file. The virtual
CPU has a host core of its own, the rest of QEMU another one. Alpine is downloaded once into
~/.cache/myos-bench and its checksum compared. See docs/performance.md.
"""

import argparse
import datetime
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..", "..")
sys.path.insert(0, os.path.join(HERE, ".."))
from vm_expect import VMSession  # noqa: E402

ALPINE = "3.25.1"
URL = f"https://dl-cdn.alpinelinux.org/alpine/v{ALPINE.rsplit('.', 1)[0]}/releases/x86_64/"
FILES = [f"alpine-virt-{ALPINE}-x86_64.iso", f"alpine-minirootfs-{ALPINE}-x86_64.tar.gz"]
CACHE = os.path.expanduser("~/.cache/myos-bench")
MODULES = ["virtio_blk", "fat", "vfat", "nls_cp437", "nls_iso8859-1", "nls_utf8"]
MEM = "1024"


def sh(*cmd, **kw):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, **kw).stdout


def fetch(name):
    path = os.path.join(CACHE, name)
    if not os.path.exists(path):
        os.makedirs(CACHE, exist_ok=True)
        print("downloading", URL + name, flush=True)
        want = urllib.request.urlopen(URL + name + ".sha256", timeout=60).read().split()[0].decode()
        with urllib.request.urlopen(URL + name, timeout=60) as r, open(path + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        with open(path + ".part", "rb") as f:
            got = hashlib.file_digest(f, "sha256").hexdigest()
        if got != want:
            sys.exit(f"{name}: wrong checksum")
        os.rename(path + ".part", path)
    return path


class Cpio:
    """An initramfs (the "newc" format)"""

    def __init__(self):
        self.out, self.ino, self.dirs = bytearray(), 1, set()

    def add(self, name, mode, data=b"", rdev=(0, 0)):
        name = name.strip("/")
        up = os.path.dirname(name)
        if up and up not in self.dirs:
            self.add(up, 0o40755)
        if mode & 0o170000 == 0o40000:
            if name in self.dirs:
                return
            self.dirs.add(name)
        self.ino += 1
        fields = [self.ino, mode, 0, 0, 1, 0, len(data), 0, 0, rdev[0], rdev[1], len(name) + 1, 0]
        self.out += b"070701" + b"".join(b"%08X" % v for v in fields) + name.encode() + b"\0"
        self.out += bytes(-len(self.out) % 4) + data
        self.out += bytes(-len(self.out) % 4)

    def done(self):
        self.add("TRAILER!!!", 0)
        return bytes(self.out)


def linux_files(work):
    """Kernel and initramfs: the Alpine root file system, the modules for the disk, and a start script"""
    iso, rootfs = map(fetch, FILES)
    for f in ("vmlinuz-virt", "modloop-virt"):
        sh("xorriso", "-osirrox", "on", "-indev", iso, "-extract", "/boot/" + f, os.path.join(work, f))
    mods = os.path.join(work, "mods")
    sh("unsquashfs", "-q", "-n", "-d", mods, os.path.join(work, "modloop-virt"))
    c = Cpio()
    with tarfile.open(rootfs) as t:
        for m in t:
            if m.isdir():
                c.add(m.name[2:] if m.name.startswith("./") else m.name, 0o40000 | m.mode) if m.name not in (".", "./") else None
            elif m.issym():
                c.add(m.name.removeprefix("./"), 0o120777, m.linkname.encode())
            elif m.isfile():
                c.add(m.name.removeprefix("./"), 0o100000 | m.mode, t.extractfile(m).read())
    found = {}
    for d, _, files in os.walk(mods):
        for f in files:
            found[re.sub(r"\.ko(\.gz|\.xz|\.zst)?$", "", f)] = os.path.join(d, f)
    load = ""
    for name in MODULES:
        path = found.get(name) or found.get(name.replace("-", "_"))
        if not path:
            continue  # built in
        with open(path, "rb") as f:
            c.add("lib/bench/" + os.path.basename(path), 0o100644, f.read())
        load += f"insmod /lib/bench/{os.path.basename(path)}\n"
    c.add("init", 0o100755, f"""#!/bin/sh
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev; mkdir -p /mnt /dev/shm
mount -t tmpfs shm /dev/shm; ip link set lo up
{load}mount -t vfat -o iocharset=iso8859-1 /dev/vda /mnt || echo MOUNT-FAILED
uname -a; cat /proc/cmdline; free -k
echo BENCH-READY
grep -q bench_idle /proc/cmdline && sleep 60
/mnt/home/bench /mnt/home/bench.out /mnt/home /dev/shm $(sed -n 's/.*bench_only=\\([^ ]*\\).*/\\1/p' /proc/cmdline | tr , ' ')
umount /mnt; sync; echo BENCH-OFF; poweroff -f
""".encode())
    path = os.path.join(work, "initramfs")
    with open(path, "wb") as f:
        f.write(c.done())
    return os.path.join(work, "vmlinuz-virt"), path


def pin(pid, cores):
    """The virtual CPU on one core, everything else of QEMU on another"""
    if len(cores) < 2:
        return
    for _ in range(50):
        for tid in os.listdir(f"/proc/{pid}/task"):
            with open(f"/proc/{pid}/task/{tid}/comm") as f:
                if "CPU 0" in f.read():
                    os.sched_setaffinity(int(tid), {cores[0]})
                    return
        time.sleep(0.1)
    raise RuntimeError("no thread for the virtual CPU")


def machine(disk, tcg):
    """The options that both guests share"""
    return ["qemu-system-x86_64", "-name", "bench,debug-threads=on", "-machine", "pc", "-smp", "1", "-m", MEM,
            *(["-cpu", "max"] if tcg else ["-enable-kvm", "-cpu", "host"]), "-vga", "std",
            "-drive", f"if=none,id=d0,file={disk},format=raw", "-device", "virtio-blk-pci,drive=d0",
            "-serial", "stdio", "-display", "none", "-no-reboot"]


def run_guest(guest, work, bench, args, linux):
    disk = os.path.join(work, guest + ".img")
    sh("cp", "--sparse=always", os.path.join(ROOT, "disk.img"), disk)
    sh("mcopy", "-o", "-i", disk, bench, "::/home/bench")
    cmd = machine(disk, args.tcg)
    if guest == "myos":
        cmd += ["-cdrom", args.iso, "-boot", "d"]
    else:
        line = "console=ttyS0 quiet panic=-1" + (" mitigations=off" if guest == "linux" else "")
        cmd += ["-kernel", linux[0], "-initrd", linux[1], "-append", line + (" bench_only=" + args.only if args.only else "")]
    cores = sorted(os.sched_getaffinity(0))
    cores = [cores[4], cores[8]] if len(cores) > 8 else cores[:2]
    vm = VMSession(cmd, log_path=os.path.join(work, guest + ".log"), echo=False)
    try:
        if len(cores) == 2:
            for tid in os.listdir(f"/proc/{vm.proc.pid}/task"):
                os.sched_setaffinity(int(tid), {cores[1]})
            pin(vm.proc.pid, cores)
        slow = 10 if args.tcg else 1
        if guest == "myos":
            if not vm.wait_boot_ready(timeout=60 * slow):
                raise RuntimeError("did not boot: " + vm.accum[-1500:])
            time.sleep(3)  # until the services have started
            vm.send_line("/home/bench /home/bench.out /home /dev/shm " + args.only.replace(",", " "))
        elif vm.wait_for("BENCH-READY", timeout=60 * slow) is None:
            raise RuntimeError("did not boot: " + vm.accum[-1500:])
        started, seen = time.monotonic(), 0
        while "BENCH-DONE" not in vm.accum:
            if vm.proc.poll() is not None or time.monotonic() - started > args.limit * slow:
                print(f"{guest}: stopped early; tail:\n{vm.accum[-1500:]}", flush=True)
                break
            vm.wait_for("BENCH", timeout=5)
            done = re.findall(r"BENCH (\w+) (\d+)", vm.accum)
            for name, ms in done[seen:]:
                print(f"  {guest}: {name} ({int(ms) / 1000:.1f} s)", flush=True)
            seen = len(done)
        if guest == "myos":
            vm.poweroff(timeout=20 * slow)
        else:
            vm.wait_for("BENCH-OFF", timeout=20 * slow)
            time.sleep(1)
    finally:
        vm.close()
    out = os.path.join(work, guest + ".out")
    sh("mcopy", "-o", "-i", disk, "::/home/bench.out", out)
    results = {}
    with open(out, errors="replace") as f:
        for text in f:
            name, unit, *rest = text.split() if len(text.split()) > 2 else (text.strip(), "error", "no result")
            results[name] = {"error": " ".join(rest)} if unit == "error" else {"unit": unit, "samples": [float(x) for x in rest]}
    system = re.search(r"Linux .*", vm.accum)
    version = system[0].strip() if system and guest != "myos" else myos_version()
    return {"guest": guest, "system": version, "qemu_options": [os.path.basename(x) if x.startswith("/") else x for x in cmd[1:]], "results": results}


def myos_version():
    if "MYOS_VERSION" in os.environ:    # a copy without its history
        return os.environ["MYOS_VERSION"]
    return sh("git", "-C", ROOT, "describe", "--tags", "--always", "--dirty").strip()


def host():
    cpu = re.search(r"model name\s*: (.*)", open("/proc/cpuinfo").read())
    log = subprocess.run(["dmesg"], capture_output=True, text=True).stdout
    mhz = re.findall(r"tsc: (?:Refined TSC clocksource calibration|Detected):? ([\d.]+) MHz", log)
    if not mhz:  # measure it
        mhz = [str(measure_tsc())]
    return {"cpu": cpu[1] if cpu else "?", "cores": os.cpu_count(), "kernel": platform.release(), "tsc_mhz": float(mhz[-1]),
            "qemu": sh("qemu-system-x86_64", "--version").splitlines()[0], "load": os.getloadavg()[0],
            "nested": "hypervisor" in open("/proc/cpuinfo").read()}


def measure_tsc():
    code = ('#include <stdio.h>\n#include <time.h>\n#include <x86intrin.h>\nint main(void){struct timespec a,b;clock_gettime(CLOCK_MONOTONIC,&a);'
            'unsigned long long t=__rdtsc();do clock_gettime(CLOCK_MONOTONIC,&b);while((b.tv_sec-a.tv_sec)*1e9+(b.tv_nsec-a.tv_nsec)<1e9);'
            'printf("%.3f",(__rdtsc()-t)/((b.tv_sec-a.tv_sec)*1e6+(b.tv_nsec-a.tv_nsec)/1e3));}')
    with tempfile.TemporaryDirectory() as d:
        subprocess.run(["gcc", "-O2", "-x", "c", "-", "-o", d + "/t"], input=code, text=True, check=True)
        return float(sh(d + "/t"))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--guests", default="myos,linux,linux-default")
    ap.add_argument("--out", default=os.path.join(ROOT, "bench_results", datetime.date.today().isoformat()))
    ap.add_argument("--only", default="")
    ap.add_argument("--iso", default=os.path.join(ROOT, "myos.iso"))
    ap.add_argument("--label", default="")
    ap.add_argument("--limit", type=int, default=500, help="seconds for each guest")
    ap.add_argument("--tcg", action="store_true", help="without KVM: numbers of the emulator, not of the processor")
    args = ap.parse_args()
    if not args.tcg and not os.access("/dev/kvm", os.W_OK):
        sys.exit("no /dev/kvm; --tcg measures the emulator instead")
    os.makedirs(args.out, exist_ok=True)
    info = host()
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        bench = os.path.join(work, "bench")
        sh("musl-gcc", "-static", "-O2", "-idirafter", "/usr/include", "-idirafter", "/usr/include/x86_64-linux-gnu",
           os.path.join(HERE, "bench.c"), "-o", bench)
        guests = args.guests.split(",")
        linux = linux_files(work) if any(g != "myos" for g in guests) else None
        for guest in guests:
            print(guest, flush=True)
            r = run_guest(guest, work, bench, args, linux)
            r.update(host=info, date=datetime.datetime.now().isoformat(timespec="seconds"), accel="tcg" if args.tcg else "kvm")
            name = guest + ("-tcg" if args.tcg else "") + ("-" + args.label if args.label else "") + ".json"
            with open(os.path.join(args.out, name), "w") as f:
                json.dump(r, f, separators=(",", ":"))
                f.write("\n")
            print(f"{guest}: {len(r['results'])} results, {sum('error' in v for v in r['results'].values())} errors -> {name}", flush=True)


if __name__ == "__main__":
    main()
