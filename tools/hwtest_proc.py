#!/usr/bin/env python3
"""/proc while processes come and go, and open() with "must not exist" on a symbolic link."""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402


def main():
    seconds = 15
    with KernelVM() as vm:
        vm.check(f"proctest {seconds}", "PROCTEST PASSED", timeout=seconds + 25)
        vm.check("proctest kill", "KILLTEST PASSED", timeout=30)
        # The shell of BusyBox opens with O_EXCL when noclobber is set
        vm.check("/usr/bin/ln -s /tmp/target /tmp/link ; ash -c 'set -C; echo x > /tmp/link' ; /usr/bin/ls /tmp ; echo LISTED",
                 "LISTED", absent=("target\n",))
        for word in ("PAGE FAULT", "PANIC"):
            if word in vm.console:
                raise AssertionError(vm.console[-3000:])
        vm.poweroff()
    print("ALL PROC TESTS PASSED")


if __name__ == "__main__":
    main()
