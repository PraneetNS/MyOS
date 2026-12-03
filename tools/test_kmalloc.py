#!/usr/bin/env python3
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd


def run_qemu_cmd(cmd_input, expect_pattern, timeout=30, do_poweroff=True):
    vm = VMSession(build_qemu_cmd(mem="256"), echo=True)
    try:
        assert vm.wait_prompt(timeout=45), "VM failed to boot"
        vm.send_line(cmd_input)
        vm.wait_for(expect_pattern, timeout=timeout)
        if do_poweroff:
            vm.wait_prompt(timeout=10)
            vm.poweroff(timeout=10)
        return vm.accum
    finally:
        vm.close()


print("=== 1. Testing kmalloc 1024-walk-bound fallback ===")
out1 = run_qemu_cmd("kheap_test.elf", "KMALLOC_WALK_BOUND_OK")
assert "kmalloc 1024-walk-bound fallback verified" in out1
assert "KMALLOC_WALK_BOUND_OK" in out1
print("[PASS] 1024-walk-bound fallback path verified!")

print("\n=== 2. Testing kmalloc from ISR in DEBUG build (KHEAP_DEBUG=1) ===")
out2 = run_qemu_cmd("kheap_test.elf --isr", "ILLEGAL: kmalloc called from interrupt context", do_poweroff=False)
assert "KERNEL PANIC [kheap]: ILLEGAL: kmalloc called from interrupt context / ISR" in out2
print("[PASS] Debug build panics as expected on ISR kmalloc!")

print("\n=== 3. Testing kmalloc from ISR in RELEASE build (KHEAP_DEBUG=0) ===")
subprocess.run("make clean && make EXTRA_CFLAGS='-DKHEAP_DEBUG=0'", shell=True, check=True)
out3 = run_qemu_cmd("kheap_test.elf --isr", "Release build verified: kmalloc returned NULL from ISR")
assert "Release build verified: kmalloc returned NULL from ISR" in out3
print("[PASS] Release build returns NULL without panicking!")

subprocess.run("make clean && make", shell=True, check=True)
print("\nALL KMALLOC TESTS PASSED!")
