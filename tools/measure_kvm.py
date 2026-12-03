import subprocess, time, sys

cmd = [
    "qemu-system-x86_64", "-enable-kvm", "-m", "256",
    "-cdrom", "myos.iso",
    "-drive", "if=none,id=d0,file=disk.img,format=raw", "-device", "virtio-blk-pci,drive=d0",
    "-boot", "d",
    "-serial", "stdio",
    "-display", "none",
    "-no-reboot"
]

proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

# Wait for shell
out = []
start = time.time()
while time.time() - start < 15:
    line = proc.stdout.readline()
    if line:
        out.append(line)
        if "sh:/$" in line:
            break

# Send commands
proc.stdin.write("/bin/hello.elf\n")
proc.stdin.flush()
time.sleep(0.5)

proc.stdin.write("/bin/busybox.elf true\n")
proc.stdin.flush()
time.sleep(0.5)

proc.stdin.write("reboot\n")
proc.stdin.flush()

try:
    rest, _ = proc.communicate(timeout=10)
    out.append(rest)
except Exception:
    proc.kill()

full_text = "".join(out)
for line in full_text.splitlines():
    print(line)
