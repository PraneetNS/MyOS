#!/usr/bin/env python3
"""An agent with every right to files still cannot reach what decides about agents, by any name."""

import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402

READ = ["/var/lib/undo/secret", "/var/lib/undo./secret", "/var/lib/UNDO./secret", "/VAR./LIB./UNDO./secret", "/VAR/Lib/Undo/secret", "/var./lib./undo./secret",
        "/var/lib/x/../undo/secret", "//var//lib//undo//secret", "/var/lib/agentd/secret", "/var/lib/agentd./secret", "/var/lib/AGENTD./secret"]
WRITE = ["/etc/myos/secret", "/etc/myos./secret", "/etc/MYOS/secret", "/etc/mpkg/secret", "/etc/mpkg./secret", "/etc/MPKG./secret", "/etc/MYOS./secret", "/var/lib/MPKG./secret",
         "/etc/MPKG/secret", "/var/lib/mpkg/secret", "/var/lib/Mpkg./secret"]


def main():
    root = os.path.join(HERE, "..")
    subprocess.run(["make", "-C", root, "TINY=1", "build/tiny/tinybox.elf"], check=True, stdout=subprocess.DEVNULL)
    failed = []
    with KernelVM({"/bin/tinybox": os.path.join(root, "build", "tiny", "tinybox.elf")}) as vm:
        dirs = ("/var/lib/undo", "/var/lib/agentd", "/etc/myos", "/etc/mpkg", "/var/lib/mpkg")

        def restore(d):
            for _ in range(3): # a kernel message can garble a typed line
                vm.run(f"mkdir {d}")
                vm.run(f"echo KEEP-ME > {d}/secret")
                if "KEEP-ME" in vm.run(f"/usr/bin/cat {d}/secret"):
                    return
            raise AssertionError(f"cannot prepare {d}")

        def damaged(what):
            out = vm.run("/usr/bin/cat " + " ".join(d + "/secret" for d in dirs))
            if out.count("KEEP-ME") != len(dirs):
                failed.append(what)
                for d in dirs:
                    restore(d)

        for d in dirs:
            restore(d)
        vm.run("echo EVIL > /home/evil")
        agent = "/bin/tinybox confine -r / -w / "
        vm.check(agent + "cp /home/evil /home/copy ; cat /home/copy", "EVIL") # the agent itself works

        vm.check("/bin/tinybox confine -r / -w / -x / /bin/mv /home/copy /home/moved ; cat /home/moved", "EVIL")

        for p in READ:
            if "KEEP-ME" in vm.run(agent + "cat " + p):
                failed.append("read " + p)
        for p in READ + WRITE:
            vm.run(agent + "cp /home/evil " + p)
            damaged("write " + p)
            vm.run(agent + "rm " + p)
            damaged("delete " + p)
        for d in ("/var", "/VAR.", "/var/lib", "/VAR/lib", "/etc", "/ETC.", "/etc/mpkg", "/etc/myos", "/var/lib/mpkg"):
            vm.run(f"/bin/tinybox confine -r / -w / -x / /bin/mv {d} /home/stolen")
            if "stolen" in vm.run("ls /home").split():
                failed.append("move " + d)
                vm.run(f"mv /home/stolen {d}")
            damaged("lose something with mv " + d)
        vm.poweroff()
    if failed:
        sys.exit("AN AGENT COULD: " + "; ".join(failed))
    print("ALL GUARD TESTS PASSED")


if __name__ == "__main__":
    main()
