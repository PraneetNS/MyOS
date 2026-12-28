#!/usr/bin/env python3
"""Make the disk image of the small build: boot sector, kernel, then a FAT16 file system with the programs.

The boot sector is assembled here, because it needs the size and entry point of the kernel."""

import argparse
import os
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--tools", required=True, help="prefix of the cross tools, e.g. /opt/x/bin/x86_64-elf-")
p.add_argument("--boot", required=True, help="source of the boot sector")
p.add_argument("--elf", required=True, help="kernel linked for low memory")
p.add_argument("--work", required=True, help="directory for intermediate files")
p.add_argument("--size-mb", type=int, default=32)
p.add_argument("--out", required=True)
p.add_argument("files", nargs="*", help="guest path=host file, or guest path/ for a directory")
args = p.parse_args()


def tool(name, *argv):
    return subprocess.run([args.tools + name, *argv], check=True, stdout=subprocess.PIPE, text=True).stdout


def work(name):
    return os.path.join(args.work, name)


symbols = {f[2]: int(f[0], 16) for f in map(str.split, tool("nm", args.elf).splitlines()) if len(f) == 3}
tool("objcopy", "-O", "binary", args.elf, work("kernel.bin"))
kernel = open(work("kernel.bin"), "rb").read()
lma, end = symbols["kernel_start_phys"], symbols["kernel_end_phys"]
if end > 0x9F000:
    raise SystemExit(f"the kernel ends at {end:#x}, too large for the memory below 640 KB")

bss = (lma + len(kernel) + 3) & ~3
defines = {"KERNEL_SECTORS": (len(kernel) + 511) // 512, "KERNEL_SEGMENT": lma // 16, "KERNEL_ENTRY": symbols["_start"],
           "BSS_START": bss, "BSS_WORDS": (end - bss) // 4}
flags = [x for k, v in defines.items() for x in ("--defsym", f"{k}={v}")]
tool("as", "--32", *flags, args.boot, "-o", work("tiny_boot.o"))
tool("ld", "-m", "elf_i386", "-Ttext", "0x7C00", "--oformat", "binary", "-e", "0x7C00", "-o", work("boot.bin"), work("tiny_boot.o"))
boot = open(work("boot.bin"), "rb").read()
if len(boot) != 512 or boot[510:] != b"\x55\xaa":
    raise SystemExit(f"bad boot sector ({len(boot)} bytes)")

reserved = (1 + defines["KERNEL_SECTORS"] + 7) & ~7
tmp = args.out + ".tmp"
with open(tmp, "wb") as f:
    f.truncate(args.size_mb << 20)
subprocess.run(["mkfs.fat", "-F", "16", "-s", "8", "-R", str(reserved), "-n", "MYOS-TINY", tmp],
               check=True, stdout=subprocess.DEVNULL)
with open(tmp, "r+b") as f:
    old = f.read(512)
    f.seek(0)
    f.write(boot[:3] + old[3:62] + boot[62:]) # keep the file system parameters
    f.write(kernel)
for item in args.files:
    if item.endswith("/"):
        subprocess.run(["mmd", "-i", tmp, "::" + item.rstrip("/")], check=True)
    else:
        guest, host = item.split("=", 1)
        subprocess.run(["mcopy", "-i", tmp, host, "::" + guest], check=True)
os.replace(tmp, args.out)
print(f"{args.out}: kernel file {len(kernel) / 1024:.0f} KB, in memory {(end - lma) / 1024:.0f} KB")
