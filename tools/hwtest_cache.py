#!/usr/bin/env python3
"""The block cache grows into free memory and gives it back, with little and with more memory"""

import os
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402


def run(mem):
    with KernelVM(mem=mem) as vm:
        vm.check("cachetest", "CACHE PASSED", timeout=90)
        for bad in ("ASSERTION FAILED", "KERNEL PANIC", "LONG HOLD"):
            assert bad not in vm.console, vm.console[vm.console.find(bad) - 300:][:1200]
        vm.poweroff()


def main():
    failed = 0
    with ThreadPoolExecutor(2) as pool:
        for mem, job in [(m, pool.submit(run, m)) for m in ("64", "256")]:
            try:
                job.result()
                print("ok:", mem, "MB", flush=True)
            except Exception as e:
                failed += 1
                print(f"FAILED: {mem} MB: {str(e)[-1500:]}", flush=True)
    if failed:
        sys.exit(1)
    print("ALL CACHE TESTS PASSED")


if __name__ == "__main__":
    main()
