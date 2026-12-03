import subprocess, sys, time, os

def run_qemu_cmd(cmd_input, timeout=15):
    cmd = [
        'qemu-system-x86_64', '-m', '256',
        '-cdrom', 'myos.iso',
        '-drive', 'if=none,id=d0,file=disk.img,format=raw', '-device', 'virtio-blk-pci,drive=d0',
        '-boot', 'd',
        '-serial', 'stdio',
        '-display', 'none',
        '-no-reboot'
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    time.sleep(5)
    proc.stdin.write(cmd_input + '\n')
    proc.stdin.flush()
    try:
        out, _ = proc.communicate(timeout=timeout)
    except Exception:
        proc.kill()
        out, _ = proc.communicate()
    return out

print("=== 1. Testing kmalloc 1024-walk-bound fallback ===")
out1 = run_qemu_cmd("kheap_test.elf\nreboot")
print(out1)
assert "kmalloc 1024-walk-bound fallback verified" in out1
assert "KMALLOC_WALK_BOUND_OK" in out1
print("[PASS] 1024-walk-bound fallback path verified!")

print("\n=== 2. Testing kmalloc from ISR in DEBUG build (KHEAP_DEBUG=1) ===")
out2 = run_qemu_cmd("kheap_test.elf --isr")
print(out2)
assert "KERNEL PANIC [kheap]: ILLEGAL: kmalloc called from interrupt context / ISR" in out2
print("[PASS] Debug build panics as expected on ISR kmalloc!")

print("\n=== 3. Testing kmalloc from ISR in RELEASE build (KHEAP_DEBUG=0) ===")
# Build kernel with -DKHEAP_DEBUG=0
subprocess.run("make clean && make EXTRA_CFLAGS='-DKHEAP_DEBUG=0'", shell=True, check=True)
out3 = run_qemu_cmd("kheap_test.elf --isr\nreboot")
print(out3)
assert "Release build verified: kmalloc returned NULL from ISR" in out3
print("[PASS] Release build returns NULL without panicking!")

# Restore standard debug build
subprocess.run("make clean && make", shell=True, check=True)
print("\nALL KMALLOC TESTS PASSED!")
