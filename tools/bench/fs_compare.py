#!/usr/bin/env python3
"""FAT32 against MyFS as the root file system of MyOS, on the same kind of disk: fs_compare.py [--tcg] [--rounds N]

Each measurement starts with a fresh image. "synced" includes the sync at the end, so that what is still in memory counts.
"""
import os
import re
import statistics
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.dirname(HERE)]
TCG = "--tcg" in sys.argv
if TCG:
    os.environ["MYOS_NO_KVM"] = "1"
import hwtest_install  # noqa: E402
from kernel_vm import KernelVM  # noqa: E402

ROWS = [("seqwrite", "write 128 MB, synced", "MB/s"), ("seqread", "read 128 MB from the disk", "MB/s"), ("reread", "read it again from memory", "MB/s"),
        ("randwrite", "8,000 random writes of 4 KB, synced", "ms"), ("randread", "8,000 random reads of 4 KB", "ms"),
        ("fsync", "200 appends of 100 bytes, each with fsync", "ms"),
        ("create", "create 2,000 files of 2 KB, synced", "ms"), ("stat", "stat them", "ms"), ("readall", "read them", "ms"), ("unlink", "delete them, synced", "ms")]


def measure(vm):
    out = vm.run("/home/fsbench.elf /home", timeout=200)
    if "FSBENCH DONE" not in out:
        raise SystemExit(out[-2000:])
    return {k: float(v) for k, v in re.findall(r"FSBENCH (\w+) ([\d.]+)", out)}


def main():
    rounds = int(sys.argv[sys.argv.index("--rounds") + 1]) if "--rounds" in sys.argv else 3
    got = {"fat": [], "myfs": []}
    with tempfile.TemporaryDirectory(dir=os.environ.get("MYOS_TMPDIR", "/var/tmp")) as work:
        prog = f"{work}/fsbench.elf"
        subprocess.run(["musl-gcc", "-static", "-O2", f"{HERE}/fsbench.c", "-o", prog], check=True)
        t = hwtest_install.Images(work)
        image = f"{work}/files.img"
        for _ in range(rounds):     # taking turns, so that a slow moment of this machine does not hit only one
            with KernelVM({"/home/fsbench.elf": prog}, mem="512") as vm:
                got["fat"].append(measure(vm))
            # The program comes on a second disk
            subprocess.run(["truncate", "-s", "8M", image], check=True)
            subprocess.run([t.tool, "mkfs", "-f", image], check=True, stdout=subprocess.DEVNULL)
            subprocess.run([t.tool, "put", image, prog, "fsbench.elf"], check=True)
            disk = t.copy("bench")
            with hwtest_install.DiskVM(disk, "virtio", extra=["-drive", f"if=none,id=f,file={image},format=raw", "-device", "nvme,drive=f,serial=9"]) as vm:
                vm.run("mkdir /mnt ; mount /dev/nvme0n1 /mnt ; cp /mnt/fsbench.elf /home/fsbench.elf ; umount /mnt ; sync")
                got["myfs"].append(measure(vm))
    print(f"{'emulated CPU' if TCG else 'KVM'}, median of {rounds}\n\n| | FAT32 | MyFS | |\n|:---|---:|---:|:---|")
    for key, name, unit in ROWS:
        a, b = (statistics.median(r[key] for r in got[fs]) for fs in ("fat", "myfs"))
        better = (b / a if unit == "MB/s" else a / b) if a and b else 0
        says = f"{better:.1f} times faster" if better >= 1.1 else f"**{1 / better:.1f} times slower**" if better and better < 0.91 else "the same"
        print(f"| {name} | {a:,.0f} {unit} | {b:,.0f} {unit} | {says} |")


if __name__ == "__main__":
    main()
