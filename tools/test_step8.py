#!/usr/bin/env python3
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qmon import QemuMonitor, read_ppm, get_pixel, assert_pixel, has_text_pixels
from vm_expect import VMSession, build_qemu_cmd

PID = os.getpid()
SOCK_PATH = f"/tmp/myos-mon-{PID}.sock"
PPM_BOOT = f"/tmp/step8_boot_{PID}.ppm"
PPM_STILL = f"/tmp/step8_still_{PID}.ppm"
PPM_RESTORED = f"/tmp/step8_restored_{PID}.ppm"

for p in [SOCK_PATH, PPM_BOOT, PPM_STILL, PPM_RESTORED]:
    if os.path.exists(p):
        try:
            os.remove(p)
        except OSError:
            pass

cmd = build_qemu_cmd(mem="256", monitor_sock=SOCK_PATH)
print("Starting QEMU with -serial stdio and monitor socket...")
vm = VMSession(cmd, echo=True)
mon = None

try:
    # 1. Wait for boot shell prompt
    assert vm.wait_boot_ready(timeout=45), "Shell prompt did not appear"
    print("[PASS] Kernel booted and shell prompt ready")

    mon = QemuMonitor(sock_path=SOCK_PATH, timeout=10.0)
    print("[PASS] Connected to monitor")

    # 2. Boot screendump check (wait for deferred framebuffer flush if needed)
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        mon.screendump(PPM_BOOT)
        w, h, _ = read_ppm(PPM_BOOT)
        if (w, h) == (1024, 768) and has_text_pixels(PPM_BOOT, 0, 100):
            break
        vm._pump(0.05)
    w, h, _ = read_ppm(PPM_BOOT)
    assert (w, h) == (1024, 768)
    assert has_text_pixels(PPM_BOOT, 0, 100), "No text pixels in boot screendump"
    print("[PASS] Boot screendump 1024x768 with text console verified")

    # 3. Launch gfxdemo.elf --still via serial stdin
    print("\n--- Running gfxdemo.elf --still ---")
    vm.send_line("gfxdemo.elf --still")
    # Wait until red reference patch appears at (60, 60)
    deadline = time.monotonic() + 15.0
    while time.monotonic() < deadline:
        mon.screendump(PPM_STILL)
        px = get_pixel(PPM_STILL, 60, 60)
        if abs(px[0] - 255) <= 2 and px[1] <= 2 and px[2] <= 2:
            break
        vm._pump(0.05)
    print(f"[PASS] Captured still frame to {PPM_STILL}")

    red = get_pixel(PPM_STILL, 60, 60)
    green = get_pixel(PPM_STILL, 210, 60)
    blue = get_pixel(PPM_STILL, 360, 60)
    bg = get_pixel(PPM_STILL, 500, 500)

    print(f"Pixel (60, 60)   Red patch   = RGB{red}")
    print(f"Pixel (210, 60)  Green patch = RGB{green}")
    print(f"Pixel (360, 60)  Blue patch  = RGB{blue}")
    print(f"Pixel (500, 500) Background  = RGB{bg}")

    assert_pixel(PPM_STILL, 60, 60, (255, 0, 0), tolerance=2)
    print("[PASS] Color channel Red (255, 0, 0) verified (RGB byte order correct)")
    assert_pixel(PPM_STILL, 210, 60, (0, 255, 0), tolerance=2)
    print("[PASS] Color channel Green (0, 255, 0) verified")
    assert_pixel(PPM_STILL, 360, 60, (0, 0, 255), tolerance=2)
    print("[PASS] Color channel Blue (0, 0, 255) verified")
    assert_pixel(PPM_STILL, 500, 500, (21, 27, 39), tolerance=4)
    print("[PASS] Background pixel (21, 27, 39) verified")

    # 5. Quit gfxdemo with sendkey esc
    print("\n--- Sending sendkey esc to quit gfxdemo ---")
    mon.sendkey("esc")
    assert vm.wait_for("Still mode completed", timeout=10) is not None, "gfxdemo did not exit on ESC"
    assert vm.wait_prompt(timeout=10), "Prompt did not return after gfxdemo"
    print("[PASS] gfxdemo exited cleanly on ESC")

    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        mon.screendump(PPM_RESTORED)
        if has_text_pixels(PPM_RESTORED, 0, 200):
            break
        vm._pump(0.05)
    assert has_text_pixels(PPM_RESTORED, 0, 200), "No text pixels after ESC restore"
    print("[PASS] Console restored after ESC: text console screendump confirmed")

    # 6. Input check: mouse
    print("\n--- Running mousetest.elf --events ---")
    pos = len(vm.accum)
    vm.send_line("mousetest.elf --events")
    assert vm.wait_for("Waiting for mouse events on /dev/input/mouse0", timeout=15) is not None
    mon.mouse_move(50, 20)
    assert vm.wait_for("EVENT: REL_X", timeout=5) is not None
    mon.mouse_button(1)
    mon.mouse_button(0)
    assert vm.wait_for("Events received", timeout=10) is not None
    assert vm.wait_prompt(timeout=10)
    out = vm.accum[pos:]
    assert "REL_X dx=50" in out or "REL_X=1" in out
    assert "REL_Y dy=20" in out or "REL_Y=1" in out
    assert "BTN_LEFT value=1" in out or "BTN_LEFT=1" in out
    print("[PASS] Mouse injection (mouse_move 50 20, mouse_button 1) verified")

    # 7. Input check: keyboard & K_OFF isolation
    print("\n--- Running kbdtest.elf --events ---")
    pos = len(vm.accum)
    vm.send_line("kbdtest.elf --events")
    assert vm.wait_for("Waiting for key 'a' events on /dev/input/kbd0", timeout=15) is not None
    mon.sendkey("a")
    assert vm.wait_for("Keyboard events received", timeout=10) is not None
    assert vm.wait_prompt(timeout=10)
    out = vm.accum[pos:]
    assert "keycode=30 value=1 (press)" in out
    assert "keycode=30 value=0 (release)" in out
    print("[PASS] Raw keyboard event injection (sendkey a -> keycode 30) verified")

    # Verify shell prompt accepted typed command after kbdtest exit (K_XLATE restored)
    vm.run_cmd("echo KBD_XLATE_OK", expect="KBD_XLATE_OK", timeout=10)
    print("[PASS] Shell keyboard input translation (K_XLATE) restored")

    vm.poweroff(timeout=15)

except Exception as e:
    print(f"\n[FAIL] Test error: {e}")
    if mon:
        try:
            mon.cmd("quit")
        except Exception:
            pass
    raise
finally:
    vm.close()
    for p in [SOCK_PATH, PPM_BOOT, PPM_STILL, PPM_RESTORED]:
        if os.path.exists(p):
            try:
                os.remove(p)
            except OSError:
                pass

# 8. VGA fallback boot test
print("\n--- Running VGA text fallback boot test (-vga none) ---")
fvm = VMSession(build_qemu_cmd(mem="256", vga="none"), echo=True)
try:
    assert fvm.wait_boot_ready(timeout=45), "VGA fallback boot failed"
    fvm.run_cmd("echo VGA_FALLBACK_OK", expect="VGA_FALLBACK_OK", timeout=15)
    assert "BOOT OK" in fvm.accum, "VGA fallback boot log missing BOOT OK"
    assert "VGA_FALLBACK_OK" in fvm.accum, "VGA fallback shell failed"
    fvm.poweroff(timeout=15)
    print("[PASS] -vga none fallback boot verified: kernel booted into text console and ran shell")
finally:
    fvm.close()
