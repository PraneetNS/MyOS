#!/usr/bin/env python3
"""Boot MyOS in text mode with extra hardware or files, and run shell commands in it. For driver tests."""

import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from vm_expect import VMSession, build_qemu_cmd, kvm_available  # noqa: E402

SLOW = 1 if kvm_available() else 5


def readable(text):
    """Without the statistics that the kernel prints about each program start"""
    noise = ("PROFILE", "METRICS", "BREAKDOWN", "====", " cycles", "Binary size", "[elf]", "process exited", "sending signal 17")
    return "\n".join(line for line in text.split("\n") if line.strip() and not any(n in line for n in noise))


class KernelVM:
    """
    with KernelVM(files={"/home/x.img": "/host/x.img"}, extra=["-device", ...]) as vm:
        out = vm.run("mount /home/x.img /mnt && ls /mnt")
    """

    def __init__(self, files=None, extra=(), mem="256", disk=None, iso="myos.iso", net=False, blk="virtio"):
        self.work = tempfile.mkdtemp(prefix="myos_kvm_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
        self.disk = os.path.join(self.work, "disk.img")
        subprocess.run(["cp", "--sparse=always", disk or os.path.join(HERE, "..", "disk.img"), self.disk], check=True)
        for guest, host in (files or {}).items():
            subprocess.run(["mcopy", "-o", "-i", self.disk, host, "::" + guest], check=True)
        cmd = build_qemu_cmd(disk=self.disk, iso=os.path.join(HERE, "..", iso), mem=mem, net=net, extra=list(extra))
        self.log = os.path.join(self.work, "serial.log")
        self.vm = VMSession(cmd, log_path=self.log, echo=False)
        self.marks = 0

    def __enter__(self):
        if not self.vm.wait_boot_ready(timeout=60 * SLOW):
            tail = self.vm.accum[-2500:]
            self.__exit__()
            raise AssertionError("did not boot; tail:\n" + tail)
        return self

    def __exit__(self, *exc):
        self.vm.close()
        if os.environ.get("MYOS_KEEP"):
            print("kept", self.work)
        else:
            shutil.rmtree(self.work, ignore_errors=True)

    @property
    def console(self):
        return self.vm.accum.replace("\r", "")

    def run(self, cmd, timeout=30):
        """Output of a command in the MyOS shell (kernel messages can be mixed in)"""
        start = self.vm.cursor = len(self.vm.accum)
        self.marks += 1
        end = f"END-{self.marks}-"
        self.vm.send_line(cmd + " ; echo 'E'" + end[1:]) # quoted, so the echoed input does not match
        if self.vm.wait_for(end, timeout=timeout * SLOW) is None:
            raise AssertionError(f"no answer to `{cmd}`; tail:\n{self.vm.accum[-1500:]}")
        return self.vm.accum[start:].replace("\r", "").replace(cmd, "", 1) # without the echoed command

    def check(self, cmd, *want, absent=(), timeout=30):
        out = self.run(cmd, timeout)
        for w in want:
            if w not in out:
                raise AssertionError(f"`{cmd}`: missing {w!r} in:\n{readable(out)[-2500:]}")
        for w in absent:
            if w in out:
                raise AssertionError(f"`{cmd}`: unexpected {w!r} in:\n{readable(out)[-2500:]}")
        return out

    def poweroff(self):
        self.vm.poweroff(timeout=20 * SLOW)
