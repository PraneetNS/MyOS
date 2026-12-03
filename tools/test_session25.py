import os, sys, time, subprocess

cmd = [
    "qemu-system-x86_64", "-vga", "std", "-m", "256",
    "-drive", "if=none,id=d0,file=disk.img,format=raw",
    "-device", "virtio-blk-pci,drive=d0",
    "-netdev", "user,id=n0",
    "-device", "virtio-net-pci,netdev=n0",
    "-cdrom", "myos.iso", "-boot", "d",
    "-serial", "stdio", "-display", "none",
    "-no-reboot"
]
if os.path.exists("/dev/kvm") and os.access("/dev/kvm", os.R_OK | os.W_OK):
    cmd.extend(["-enable-kvm", "-cpu", "host"])

proc = subprocess.Popen(
    cmd,
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
    bufsize=0
)
os.set_blocking(proc.stdout.fileno(), False)

accum = ""
read_cursor = 0

def read_until(pattern, timeout=30):
    global accum, read_cursor
    start = time.time()
    while time.time() - start < timeout:
        idx = accum.find(pattern, read_cursor)
        if idx != -1:
            read_cursor = idx + len(pattern)
            return True
        try:
            chunk = os.read(proc.stdout.fileno(), 4096).decode('utf-8', errors='ignore')
            if chunk:
                accum += chunk
                sys.stdout.write(chunk)
                sys.stdout.flush()
                idx = accum.find(pattern, read_cursor)
                if idx != -1:
                    read_cursor = idx + len(pattern)
                    return True
        except (BlockingIOError, InterruptedError):
            pass
        time.sleep(0.02)
    return False

def run_cmd(command, expect_pattern=None, timeout=60):
    print(f"\n==========================================")
    print(f">>> RUNNING: {command}")
    print(f"==========================================")
    proc.stdin.write(f"{command}\n".encode('utf-8'))
    proc.stdin.flush()
    if expect_pattern:
        ok = read_until(expect_pattern, timeout=timeout)
        if not ok:
            print(f"FAILED waiting for expected pattern '{expect_pattern}' after running '{command}'")
            return False
    ok_prompt = read_until("sh:/$", timeout=timeout)
    if not ok_prompt:
        print(f"FAILED waiting for prompt after running '{command}'")
        return False
    return True

if not read_until("sh:", timeout=30):
    print("FAILED TO BOOT TO SHELL")
    proc.kill()
    sys.exit(1)

# Verify BOTH virtio-blk and virtio-net initialized during boot
assert "[virtio_blk]" in accum and "Device not found" not in accum, \
    "Expected both virtio-blk and virtio-net to initialize cleanly (no Device not found)"
assert "[virtio_net]" in accum, "Expected virtio_net driver to initialize"

proc.stdin.write(b"\n")
proc.stdin.flush()
time.sleep(0.5)

print("\n--- SHELL READY (virtio-blk + virtio-net ACTIVE) ---")
time.sleep(1)

assert run_cmd("/bin/hello_dyn", expect_pattern="HELLO_DYN_OK", timeout=20)
assert run_cmd("/bin/busybox_dyn uname -a", expect_pattern="MyOS", timeout=20)
assert run_cmd("ifconfig", expect_pattern="eth0", timeout=20)
assert run_cmd("ping -c 1 10.0.2.2", expect_pattern="bytes from 10.0.2.2", timeout=20)
assert run_cmd("blktest.elf", expect_pattern="integrity verified", timeout=30)
assert run_cmd("dyn_sandbox_test.elf", expect_pattern="ALL DYNAMIC-LINKING SANDBOX TESTS PASSED!", timeout=30)
assert run_cmd("epolltest.elf", expect_pattern="ALL EPOLL COVERAGE TESTS PASSED!", timeout=60)
assert run_cmd("limittest.elf", expect_pattern="ALL RESOURCE LIMIT TESTS PASSED!", timeout=30)
assert run_cmd("leak_stageb.elf", expect_pattern="ALL STAGE B LIFETIME & LEAK TESTS PASSED!", timeout=90)
assert run_cmd("bugfix_regress.elf", expect_pattern="ALL BUGFIX REGRESSION TESTS PASSED!", timeout=90)
assert run_cmd("unint_test.elf", expect_pattern="ALL UNINTERRUPTIBLE WAIT TESTS PASSED!", timeout=90)

print("\n==========================================")
print("SUCCESS: Session 25 (virtio-blk + virtio-net + Stage B) PASSED!")
print("==========================================")
proc.stdin.write(b"poweroff\n")
proc.stdin.flush()
try:
    proc.wait(timeout=10)
except Exception:
    proc.kill()
sys.exit(0)
