#!/usr/bin/env python3
"""A USB disk with ext2 is pulled out while MyOS writes to it, and plugged in again."""

import hashlib
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from ext_model import mkfs  # noqa: E402
from hwtest_usb import Qmp, healthy, wait  # noqa: E402
from kernel_vm import SLOW, KernelVM  # noqa: E402


def main():
    keep = os.urandom(200000)
    digest = hashlib.sha256(keep).hexdigest()
    with tempfile.TemporaryDirectory() as tmp:
        src, sock = os.path.join(tmp, "keep.bin"), os.path.join(tmp, "qmp")
        with open(src, "wb") as f:
            f.write(keep)
        image = mkfs(os.path.join(tmp, "stick.img"), 32768, "-t", "ext2")
        with KernelVM({"/home/keep.bin": src}, ["-qmp", f"unix:{sock},server,nowait", "-device", "qemu-xhci,id=xhci"]) as vm:
            qmp = Qmp(sock)
            vm.run("mkdir /mnt")
            for n in range(4):
                qmp.hmp(f"drive_add 0 if=none,id=u{n},file={image},format=raw")
                qmp.hmp(f"device_add usb-storage,bus=xhci.0,port=1,drive=u{n},id=stick")
                wait(vm, "] sda: ", n + 1)
                vm.check("mount /dev/sda /mnt ; echo RC=$?", "RC=0")
                if n == 0:
                    vm.check("cp /home/keep.bin /mnt/keep.bin ; sync ; echo RC=$?", "RC=0")
                vm.check("/usr/bin/sha256sum /mnt/keep.bin", digest)

                # The disk goes away at a different moment each time: files, directories and free space all change
                done = f"WRITER-{n}-ENDED"
                vm.vm.send_line(f"for i in 1 2 3 4 5 6 7 8 9; do /usr/bin/mkdir -p /mnt/r{n}/$i ; "
                                f"/usr/bin/dd if=/dev/zero of=/mnt/r{n}/$i/f bs=4096 count=700 ; sync ; done ; echo '{done[0]}'{done[1:]}")
                time.sleep((0.2 + 0.23 * n) * SLOW)
                qmp.hmp("device_del stick")
                wait(vm, "[usb] device 46f4:0001 removed", n + 1)
                wait(vm, done, timeout=60)
                vm.check("/usr/bin/touch /mnt/new ; echo RC=$?", "RC=1") # must not pretend
                vm.check("umount /mnt ; cat /proc/mounts", absent=("/mnt",))
                time.sleep(1.2 * SLOW)
                vm.check("cat /proc/partitions", absent=("sda",))
                healthy(vm)

                # ext2 has no journal: e2fsck may repair counters and lost inodes, but nothing that was synced is lost
                r = subprocess.run(["e2fsck", "-fy", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                if r.returncode > 1:
                    raise AssertionError(f"round {n}: e2fsck cannot repair the disk ({r.returncode}):\n{r.stdout[-2000:]}")
                for bad in ("Multiply-claimed", "deleted/unused inode", "Illegal block"):
                    if bad in r.stdout:
                        raise AssertionError(f"round {n}: {bad}:\n{r.stdout[-2000:]}")
            vm.poweroff()
    print("ALL UNPLUG TESTS PASSED")


if __name__ == "__main__":
    main()
