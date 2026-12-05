#!/usr/bin/env python3
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd

parser = argparse.ArgumentParser(description="MyOS Sysfuzz Test Runner")
parser.add_argument("--iterations", type=int, default=1000, help="Number of fuzz iterations")
parser.add_argument("--seed", type=str, default="0x12345678", help="PRNG seed")
parser.add_argument("--timeout", type=int, default=120, help="Fuzz timeout in seconds")
parser.add_argument("--profile", type=str, default=None, help="Optional agent syscall profile")
args = parser.parse_args()

vm = VMSession(build_qemu_cmd(mem="256"), echo=True)
ok = False
start_fuzz = None
end_fuzz = None
try:
    assert vm.wait_prompt(timeout=45), "VM failed to boot"
    cmd = f"sysfuzz.elf --iterations {args.iterations} --seed {args.seed}"
    if args.profile:
        cmd += f" --profile {args.profile}"
    vm.send_line(cmd)
    if vm.wait_for("Target iterations:", timeout=20) is not None:
        start_fuzz = time.monotonic()
    res = vm.wait_for(r"(PASS|FAIL): SYSFUZZ[^\r\n]*[\r\n]", timeout=args.timeout, regex=True)
    end_fuzz = time.monotonic()
    ok = (res is not None and "PASS: SYSFUZZ PASSED WITH ZERO CRASHES, LEAKS, OR ESCAPES" in res)
    vm.wait_prompt(timeout=15)
    vm.poweroff(timeout=10)
finally:
    vm.close()

if start_fuzz and end_fuzz:
    elapsed = end_fuzz - start_fuzz
    rate = args.iterations / elapsed if elapsed > 0 else 0
    print(f"\n[PERF] Fuzz duration: {elapsed:.2f}s, rate: {rate:.1f} calls/sec\n")

if ok:
    print("SYSFUZZ_OK")
    sys.exit(0)
else:
    print("SYSFUZZ_FAILED")
    sys.exit(1)
