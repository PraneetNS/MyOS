#!/usr/bin/env python3
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd

vm = VMSession(build_qemu_cmd(mem="256"), echo=True)
try:
    assert vm.wait_prompt(timeout=45), "VM failed to boot"
    vm.run_cmd("stacktest.elf", expect="PASS: child terminated with SIGSEGV", timeout=30)
    vm.run_cmd("cat /proc/self/status", timeout=15)
    vm.poweroff(timeout=10)
finally:
    vm.close()
