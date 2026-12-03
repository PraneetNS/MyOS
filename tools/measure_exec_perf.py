import subprocess, sys, time, re

def run_exec_perf():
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
    
    # Wait for boot and shell prompt
    time.sleep(5)
    
    # 1. Run hello.elf
    print(">>> Executing hello.elf...")
    proc.stdin.write("hello.elf\n")
    proc.stdin.flush()
    time.sleep(2)
    
    # 2. Run busybox.elf
    print(">>> Executing busybox.elf true...")
    proc.stdin.write("busybox.elf true\n")
    proc.stdin.flush()
    time.sleep(3)
    
    # 3. Reboot cleanly
    print(">>> Sending reboot...")
    proc.stdin.write("reboot\n")
    proc.stdin.flush()
    
    try:
        out, _ = proc.communicate(timeout=15)
    except Exception:
        proc.kill()
        out, _ = proc.communicate()
        
    return out

if __name__ == '__main__':
    raw = run_exec_perf()
    print("=== RAW QEMU SERIAL OUTPUT ===")
    print(raw)
    
    # Find all EXEC_METRICS and EXEC_BREAKDOWN blocks
    print("\n=== EXTRACTED EXEC BREAKDOWNS ===")
    for block in re.findall(r'(\[EXEC_BREAKDOWN\].*?Total Execve Cost : \d+ cycles)', raw, re.DOTALL):
        print("------------------------------------------------------------")
        print(block)
