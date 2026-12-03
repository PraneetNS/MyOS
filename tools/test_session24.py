#!/usr/bin/env python3
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd

cmd = build_qemu_cmd(mem="256")
vm = VMSession(cmd, echo=True)

try:
    assert vm.wait_boot_ready(timeout=45), "FAILED TO BOOT TO SHELL"
    print("\n--- SHELL READY ---")

    print("\n==========================================")
    print(">>> RUNNING: threadtest.elf")
    print("==========================================")
    vm.run_cmd("threadtest.elf", expect="ALL THREAD TESTS PASSED (20/20)", timeout=120)

    print("\n==========================================")
    print("SUCCESS: Session 24 POSIX Threads & Futex suite passed!")
    print("==========================================")
    vm.poweroff(timeout=15)
finally:
    vm.close()
sys.exit(0)
