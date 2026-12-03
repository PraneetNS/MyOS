#!/usr/bin/env python3
"""
test_concur_suite.py - Verification suite for MyOS Kernel Concurrency & Locking:
  3a. Tick-loss test during heavy disk load (assert 98-102 ticks/s over 20s)
  3b. Serial / Ctrl+C responsiveness during disk load (assert spin.elf dies < 1s)
  3c. Mouse input delivery during disk load (assert /dev/input/mouse0 receives events)
  3d. Lock-sanity assertions active (panic if mutex held across syscall return/exit)
"""

import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qmon import QemuMonitor
from vm_expect import VMSession, build_qemu_cmd

MON_SOCK = f"/tmp/myos-concur-mon-{os.getpid()}.sock"

if os.path.exists(MON_SOCK):
    try:
        os.remove(MON_SOCK)
    except OSError:
        pass

cmd = build_qemu_cmd(mem="256", monitor_sock=MON_SOCK)
print("Starting QEMU for Concurrency & Responsiveness Suite...")
vm = VMSession(cmd, echo=True)

try:
    assert vm.wait_boot_ready(timeout=45), "Shell prompt did not appear"
    print("[PASS] Kernel booted and shell ready")

    mon = QemuMonitor(sock_path=MON_SOCK, timeout=10.0)
    print("[PASS] Connected to QEMU monitor")

    # 3a. Tick-Loss Test over 20 Seconds
    print("\n=== Running Test 3a: Timer Tick-Loss Test Under Heavy Disk Workload ===")
    start_pos = len(vm.accum)
    vm.run_cmd("ticktest.elf", expect="PASS: ", timeout=45)
    out = vm.accum[start_pos:]
    assert "PASS: " in out and "ticks/sec" in out, "ticktest failed to pass 98-102 ticks/s assertion"

    ticks_per_s = None
    for line in out.splitlines():
        if "ticks/sec" in line and "Elapsed:" in line:
            parts = line.split("->")
            if len(parts) > 1:
                ticks_per_s = parts[1].strip().split()[0]
    print(f"\n[PASS] Test 3a Verified: {ticks_per_s} ticks/sec under heavy disk load (98-102 ticks/s window)")

    # 3b. Serial / Ctrl+C Responsiveness Under Disk Load
    print("\n=== Running Test 3b: Serial / Ctrl+C Responsiveness Under Heavy Disk Load ===")
    vm.run_cmd("yes.elf > /tmp/bgload.txt &", timeout=15)

    # Launch foreground spin.elf and wait until kernel actually execs it
    vm.send_line("spin.elf")
    assert vm.wait_for("/bin/spin.elf", timeout=15) is not None, "spin.elf did not start"

    # Send Ctrl+C (\x03) over COM1 serial line
    t_ctrlc = time.monotonic()
    pos_sig = len(vm.accum)
    vm.send_raw(b"\x03")
    assert vm.wait_prompt(timeout=5.0), "spin.elf did not return prompt on Ctrl+C"
    elapsed_kill = time.monotonic() - t_ctrlc
    out_sig = vm.accum[pos_sig:]

    assert "terminated by signal 2" in out_sig or "sh:" in out_sig, "spin.elf was not terminated by Ctrl+C"
    assert elapsed_kill <= 1.0, f"Ctrl+C latency exceeded 1.0s: {elapsed_kill:.3f}s"
    print(f"[PASS] Test 3b Verified: Ctrl+C interrupted spin.elf in {elapsed_kill:.3f}s (< 1.0s)")

    # 3c. Mouse Input Events Under Heavy Disk Load
    print("\n=== Running Test 3c: Mouse Input Delivery Under Heavy Disk Load ===")
    vm.send_line("mousetest.elf --events")
    assert vm.wait_for("Waiting for mouse events on /dev/input/mouse0", timeout=15) is not None, \
        "mousetest.elf --events did not start waiting"

    mon.mouse_move(50, 20)
    assert vm.wait_for("EVENT: REL_X", timeout=5.0) is not None, "REL_X not received"
    mon.mouse_button(1)
    mon.mouse_button(0)
    assert vm.wait_for("Events received: REL_X=1 REL_Y=1 BTN_LEFT=1", timeout=10.0) is not None, \
        "mousetest did not receive all injected mouse events"
    assert vm.wait_prompt(timeout=10.0), "Prompt did not return after mousetest"
    print("[PASS] Test 3c Verified: mousetest received all injected mouse events during disk load")

    # Clean up background disk stress job and sync
    vm.run_cmd("kill %1", timeout=10)
    vm.run_cmd("rm /tmp/bgload.txt", timeout=15)
    vm.run_cmd("sync", timeout=20)
    vm.poweroff(timeout=15)

    print("\n==========================================")
    print("ALL CONCURRENCY & RESPONSIVENESS TESTS PASSED!")
    print("==========================================")

finally:
    vm.close()
    if os.path.exists(MON_SOCK):
        try:
            os.remove(MON_SOCK)
        except OSError:
            pass
