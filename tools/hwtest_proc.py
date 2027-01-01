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
        def log_is_clean():
            for word in ("PAGE FAULT", "PANIC", "kernel stack overflow", "ASSERTION FAILED"):
                if word in vm.console:
                    raise AssertionError(f"{word} in the log:\n" + vm.console[max(0, vm.console.index(word) - 300):][:3000])

        try:
            vm.check(f"proctest {seconds}", "PROCTEST PASSED", timeout=seconds + 25)
            vm.check("proctest fork", "FORKTEST PASSED", timeout=60)
            for _ in range(3):
                vm.check("maptest", "MAPS PASSED", timeout=60)
            vm.check("proctest kill", "KILLTEST PASSED", timeout=30)
            # The shell of BusyBox opens with O_EXCL when noclobber is set
            vm.check("/usr/bin/ln -s /tmp/target /tmp/link ; ash -c 'set -C; echo x > /tmp/link' ; /usr/bin/ls /tmp ; echo LISTED",
                     "LISTED", absent=("target\n",))
        except AssertionError:
            log_is_clean() # the reason, if the kernel has said one, and not only that nobody answers
            raise
        log_is_clean()
        vm.poweroff()
    print("ALL PROC TESTS PASSED")


if __name__ == "__main__":
    main()
