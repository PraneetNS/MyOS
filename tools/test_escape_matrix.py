#!/usr/bin/env python3
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd

vm = VMSession(build_qemu_cmd(mem="256"), echo=True)
ok = False
try:
    assert vm.wait_prompt(timeout=45), "VM failed to boot"
    vm.send_line("escape_test.elf")
    res = vm.wait_for(r"ESCAPE_MATRIX_(ALL_PASSED|FAILURES_DETECTED)", timeout=60, regex=True)
    ok = (res == "ESCAPE_MATRIX_ALL_PASSED")
    vm.wait_prompt(timeout=10)
    vm.poweroff(timeout=10)
finally:
    vm.close()

if ok:
    print("\nESCAPE_MATRIX_OK")
    sys.exit(0)
else:
    print("\nESCAPE_MATRIX_FAILED")
    sys.exit(1)
