import subprocess, sys, time, threading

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

output_lines = []
finished_event = threading.Event()

def reader():
    for line in iter(proc.stdout.readline, ''):
        output_lines.append(line)
        if "ESCAPE_MATRIX_ALL_PASSED" in line or "ESCAPE_MATRIX_FAILURES_DETECTED" in line:
            finished_event.set()

t = threading.Thread(target=reader, daemon=True)
t.start()

time.sleep(5)
proc.stdin.write('escape_test.elf\n')
proc.stdin.flush()

finished_event.wait(timeout=30)

try:
    proc.stdin.write('reboot\n')
    proc.stdin.flush()
except Exception:
    pass

time.sleep(2)
try:
    proc.terminate()
except Exception:
    pass

out = "".join(output_lines)
print(out)

if "ESCAPE_MATRIX_ALL_PASSED" in out:
    print("\nESCAPE_MATRIX_OK")
    sys.exit(0)
else:
    print("\nESCAPE_MATRIX_FAILED")
    sys.exit(1)
