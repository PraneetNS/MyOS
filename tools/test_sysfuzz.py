import subprocess, sys, time, argparse, threading

parser = argparse.ArgumentParser(description="MyOS Sysfuzz Test Runner")
parser.add_argument("--iterations", type=int, default=1000, help="Number of fuzz iterations")
parser.add_argument("--seed", type=str, default="0x12345678", help="PRNG seed")
parser.add_argument("--timeout", type=int, default=120, help="Fuzz timeout in seconds")
args = parser.parse_args()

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
start_fuzz_time = None
end_fuzz_time = None

def reader():
    global start_fuzz_time, end_fuzz_time
    for line in iter(proc.stdout.readline, ''):
        output_lines.append(line)
        if "Target iterations:" in line:
            start_fuzz_time = time.time()
        if "PASS: SYSFUZZ" in line or "FAIL: SYSFUZZ" in line:
            end_fuzz_time = time.time()
            finished_event.set()

t = threading.Thread(target=reader, daemon=True)
t.start()

time.sleep(5)
proc.stdin.write(f'sysfuzz.elf --iterations {args.iterations} --seed {args.seed}\n')
proc.stdin.flush()

# Wait for finish or timeout
finished_event.wait(timeout=args.timeout)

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

if start_fuzz_time and end_fuzz_time:
    elapsed = end_fuzz_time - start_fuzz_time
    rate = args.iterations / elapsed if elapsed > 0 else 0
    print(f"\n[PERF] Fuzz duration: {elapsed:.2f}s, rate: {rate:.1f} calls/sec\n")

if "PASS: SYSFUZZ PASSED WITH ZERO CRASHES, LEAKS, OR ESCAPES" in out:
    print("SYSFUZZ_OK")
    sys.exit(0)
else:
    print("SYSFUZZ_FAILED")
    sys.exit(1)
