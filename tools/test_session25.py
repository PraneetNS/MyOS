#!/usr/bin/env python3
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd

cmd = build_qemu_cmd(mem="256", net=True)
vm = VMSession(cmd, echo=True)


def run_cmd(command, expect_pattern=None, timeout=90):
    print(f"\n==========================================")
    print(f">>> RUNNING: {command}")
    print(f"==========================================")
    vm.run_cmd(command, expect=expect_pattern, timeout=timeout)
    return True


try:
    assert vm.wait_boot_ready(timeout=45), "FAILED TO BOOT TO SHELL"

    # Verify BOTH virtio-blk and virtio-net initialized during boot
    assert "[virtio_blk]" in vm.accum and "Device not found" not in vm.accum, \
        "Expected both virtio-blk and virtio-net to initialize cleanly (no Device not found)"
    assert "[virtio_net]" in vm.accum, "Expected virtio_net driver to initialize"

    print("\n--- SHELL READY (virtio-blk + virtio-net ACTIVE) ---")

    assert run_cmd("/bin/hello_dyn", expect_pattern="HELLO_DYN_OK", timeout=30)
    assert run_cmd("/bin/busybox_dyn uname -a", expect_pattern="#1 UP PREEMPT", timeout=30)
    assert "SMP" not in vm.accum and "PREEMPT_DYNAMIC" not in vm.accum, \
        "uname -a must honestly report UP (no SMP/PREEMPT_DYNAMIC)"
    assert run_cmd("cat /proc/version", expect_pattern="#1 UP PREEMPT", timeout=20)
    assert run_cmd("cat /proc/cpuinfo", expect_pattern="cpu cores", timeout=20)
    assert run_cmd("cat /proc/stat", expect_pattern="cpu0", timeout=20)
    assert run_cmd("ifconfig", expect_pattern="eth0", timeout=20)
    assert run_cmd("ping -c 1 10.0.2.2", expect_pattern="bytes from 10.0.2.2", timeout=30)
    assert run_cmd("blktest.elf", expect_pattern="integrity verified", timeout=60)
    assert run_cmd("dyn_sandbox_test.elf", expect_pattern="ALL DYNAMIC-LINKING SANDBOX TESTS PASSED!", timeout=45)
    assert run_cmd("epolltest.elf", expect_pattern="ALL EPOLL COVERAGE TESTS PASSED!", timeout=60)
    assert run_cmd("limittest.elf", expect_pattern="ALL RESOURCE LIMIT TESTS PASSED!", timeout=45)
    assert run_cmd("leak_stageb.elf", expect_pattern="ALL STAGE B LIFETIME & LEAK TESTS PASSED!", timeout=120)
    assert run_cmd("bugfix_regress.elf", expect_pattern="ALL BUGFIX REGRESSION TESTS PASSED!", timeout=90)
    assert run_cmd("unint_test.elf", expect_pattern="ALL UNINTERRUPTIBLE WAIT TESTS PASSED!", timeout=90)
    assert run_cmd("scallow_test.elf", expect_pattern="ALL SYSCALL ALLOWLIST TESTS PASSED!", timeout=45)
    for prof in ("readonly-research", "no-network", "no-exec", "strict"):
        assert run_cmd(f"sysfuzz.elf --profile {prof} --iterations 2000", expect_pattern="PASS: SYSFUZZ PASSED", timeout=45)

    print("\n==========================================")
    print("SUCCESS: Session 25 (virtio-blk + virtio-net + Stage B) PASSED!")
    print("==========================================")
    vm.poweroff(timeout=15)
finally:
    vm.close()
sys.exit(0)
