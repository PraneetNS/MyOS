#!/usr/bin/env python3
"""The clock of programs and precise sleeps: with the hardware for it, without, and inside an agent"""

import os
import re
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402


def exact(vm):
    vm.check("clocktest", "CLOCK PASSED", timeout=60)
    vm.run("agentctl create clock --exec /bin")
    vm.check("agentctl run 1 /bin/clocktest", "CLOCK PASSED", timeout=60)
    places = {re.search(r"library at ([0-9a-f]+)", vm.run("clocktest where"))[1] for _ in range(4)}
    assert len(places) == 4 and "0" not in places, f"the library is at the same place: {places}"


def without_timer(vm):
    vm.check("clocktest coarse", "CLOCK PASSED", timeout=60)


def main():
    jobs = [("exact", exact, "[clock] timer of the local APIC", True, []),
            ("no local APIC", without_timer, "[clock] timer of the local APIC", False, ["-machine", "pc,accel=kvm:tcg", "-cpu", "max,-apic"])]

    def run(job):
        name, test, line, there, extra = job
        with KernelVM(extra=extra) as vm:
            assert (line in vm.console) == there, f"{line!r} in the log: {not there}"
            test(vm)
            vm.poweroff()

    failed = 0
    with ThreadPoolExecutor(2) as pool:
        for job, result in [(j, pool.submit(run, j)) for j in jobs]:
            try:
                result.result()
                print("ok:", job[0], flush=True)
            except Exception as e:
                failed += 1
                print(f"FAILED: {job[0]}: {str(e)[-1500:]}", flush=True)
    if failed:
        sys.exit(1)
    print("ALL CLOCK TESTS PASSED")


if __name__ == "__main__":
    main()
