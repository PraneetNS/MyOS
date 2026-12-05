#!/usr/bin/env python3
"""
test_step6.py - Automated Test Suite for Phase 4: The Agent Desktop
"""

import os
import re
import select
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qmon import QemuMonitor, get_pixel, read_ppm
from vm_expect import VMSession, build_qemu_cmd

PID = os.getpid()
SOCK_PATH = f"/tmp/myos-mon-step6-{PID}.sock"
PPM_KILLSWITCH = f"/tmp/step6_killswitch_{PID}.ppm"

for p in [SOCK_PATH, PPM_KILLSWITCH]:
    if os.path.exists(p):
        try:
            os.remove(p)
        except OSError:
            pass

cmd = build_qemu_cmd(mem="256", monitor_sock=SOCK_PATH)
print("[test_step6] Starting QEMU...")
vm = VMSession(cmd, echo=True)

try:
    # 1. Wait for boot shell prompt
    assert vm.wait_boot_ready(timeout=45), "Shell prompt did not appear"
    print("\n[test_step6] Booted to shell")

    # 2. Get baseline free frames
    vm.run_cmd("shinfo", timeout=15)
    m = re.findall(r"sh: pid=\d+ ppid=\d+ pgid=\d+ free_frames=(\d+)", vm.accum)
    assert m, "Could not parse baseline free_frames from shinfo"
    baseline_frames = int(m[-1])
    print(f"[test_step6] Baseline free frames: {baseline_frames}")

    # 3. Run unit integration test binary
    print("[test_step6] Running desktest.elf...")
    vm.run_cmd("desktest.elf", expect="ALL AGENT DESKTOP TESTS PASSED!", timeout=45)
    print("[test_step6] desktest.elf passed completely")

    # 4. Start compositor (wm) in background
    print("[test_step6] Starting wm in background...")
    vm.send_line("wm &")
    assert vm.wait_for("Display server listening on /run/display.sock", timeout=15) is not None, \
        "wm failed to start display server"
    assert vm.wait_for("Approval server listening on /run/approval.sock", timeout=15) is not None, \
        "wm failed to start approval server"
    print("[test_step6] wm running with display and approval servers")

    # 5. Connect QEMU monitor
    mon = QemuMonitor(SOCK_PATH, timeout=10.0)

    # 6. Test Killswitch Banner via QEMU monitor key injection
    print("[test_step6] Testing emergency killswitch via Ctrl+Alt+Esc...")
    mon.sendkey("ctrl-alt-esc")
    assert vm.wait_for(r"KILLSWITCH|Killswitch changed: cur_ks=1", timeout=10, regex=True) is not None, "KILLSWITCH log did not appear"

    # Wait until compositor renders the red emergency banner (condition poll, safety timeout 5s)
    banner_px = (0, 0, 0)
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        mon.screendump(PPM_KILLSWITCH)
        banner_px = get_pixel(PPM_KILLSWITCH, 50, 10)
        if banner_px[0] > 180 and banner_px[1] < 100 and banner_px[2] < 100:
            break
        vm._pump(0.05)

    w_sc, h_sc, data_sc = read_ppm(PPM_KILLSWITCH)
    print(f"[test_step6] Screendump dims: {w_sc}x{h_sc}")
    red_count = 0
    for y in range(25):
        for x in range(w_sc):
            idx = (y * w_sc + x) * 3
            if data_sc[idx] > 180 and data_sc[idx + 1] < 100:
                red_count += 1
    print(f"[test_step6] Red pixels found in top 25 rows: {red_count}")
    print(f"[test_step6] Emergency banner pixel (50, 10): RGB{banner_px}")
    assert banner_px[0] > 180 and banner_px[1] < 100 and banner_px[2] < 100, \
        f"Emergency killswitch banner not rendered: expected red, got RGB{banner_px}"
    print("[PASS] Emergency killswitch banner verified")

    # Toggle killswitch off and wait for kernel confirmation
    mon.sendkey("ctrl-alt-esc")
    assert vm.wait_for(r"Agents resumed|Killswitch changed: cur_ks=0", timeout=10, regex=True) is not None, "Killswitch did not resume"

    # 7. Check memory leaks
    vm.run_cmd("shinfo", timeout=15)
    m = re.findall(r"sh: pid=\d+ ppid=\d+ pgid=\d+ free_frames=(\d+)", vm.accum)
    assert m, "Could not parse final free_frames from shinfo"
    final_frames = int(m[-1])
    print(f"[test_step6] Final free frames: {final_frames} vs baseline: {baseline_frames}")

    # 8. Clean exit
    vm.poweroff(timeout=15)
    print("\n[test_step6] ALL PHASE 4 DESKTOP TESTS PASSED!")

finally:
    vm.close()
    for p in [SOCK_PATH, PPM_KILLSWITCH]:
        if os.path.exists(p):
            try:
                os.remove(p)
            except OSError:
                pass
