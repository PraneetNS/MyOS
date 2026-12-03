#!/usr/bin/env python3
"""Reusable QEMU runner for MyOS testing and benchmarking."""
import argparse, os, sys, time, subprocess

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kvm", action="store_true")
    ap.add_argument("--virtio-blk", action="store_true")
    ap.add_argument("--virtio-net", action="store_true")
    ap.add_argument("--disk", default="disk.img")
    ap.add_argument("--iso", default="myos.iso")
    ap.add_argument("--mem", default="256")
    ap.add_argument("--timeout", type=int, default=60)
    ap.add_argument("--cmd", action="append", default=[])
    ap.add_argument("--quiet-flood", action="store_true", help="Suppress [flood] lines from stdout")
    args = ap.parse_args()

    cmd = ["qemu-system-x86_64", "-vga", "std", "-m", args.mem]
    if args.kvm:
        cmd.append("-enable-kvm")
    if args.virtio_blk:
        cmd += ["-drive", f"if=none,id=d0,file={args.disk},format=raw",
                "-device", "virtio-blk-pci,drive=d0"]
    else:
        cmd += ["-drive", f"file={args.disk},format=raw,index=0,media=disk"]
    if args.virtio_net:
        cmd += ["-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"]
    cmd += ["-cdrom", args.iso, "-boot", "d", "-serial", "stdio", "-display", "none", "-no-reboot"]

    t_boot = time.time()
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    os.set_blocking(proc.stdout.fileno(), False)

    accum = ""
    cursor = 0

    def read_until(pat, timeout):
        nonlocal accum, cursor
        deadline = time.time() + timeout
        while time.time() < deadline:
            idx = accum.find(pat, cursor)
            if idx != -1:
                cursor = idx + len(pat)
                return True
            try:
                chunk = os.read(proc.stdout.fileno(), 4096).decode("utf-8", errors="replace")
                if chunk:
                    accum += chunk
                    if args.quiet_flood:
                        for ln in chunk.splitlines(True):
                            if "[flood] line " not in ln:
                                sys.stdout.write(ln)
                    else:
                        sys.stdout.write(chunk)
                    sys.stdout.flush()
                    idx = accum.find(pat, cursor)
                    if idx != -1:
                        cursor = idx + len(pat)
                        return True
            except (BlockingIOError, InterruptedError):
                pass
            if proc.poll() is not None:
                return False
            time.sleep(0.02)
        return False

    if not read_until("Type 'help'", 30):
        print("\n[RUNNER] FAILED to reach shell banner", file=sys.stderr)
        proc.kill()
        sys.exit(1)

    time.sleep(1.0)
    proc.stdin.write(b"echo __SHELL_READY__\n")
    proc.stdin.flush()
    if not read_until("\n__SHELL_READY__", 20):
        print("\n[RUNNER] FAILED to reach shell ready marker", file=sys.stderr)
        proc.kill()
        sys.exit(1)
    read_until("sh:/$", 10)

    for idx, c in enumerate(args.cmd):
        marker = f"__CMD_DONE_{idx}__"
        sys.stdout.write(f"\n>>> RUN: {c}\n")
        sys.stdout.flush()
        proc.stdin.write((c + f"\necho {marker}\n").encode("utf-8"))
        proc.stdin.flush()
        # Wait for the marker to appear TWICE (once echoed, once printed) or at line start
        if not read_until(f"\n{marker}", args.timeout):
            print(f"\n[RUNNER] TIMEOUT waiting for completion of: {c}", file=sys.stderr)
            proc.kill()
            sys.exit(2)
        read_until("sh:/$", 5)

    proc.stdin.write(b"poweroff\n")
    proc.stdin.flush()
    read_until("Powering off", 15)
    try:
        proc.wait(timeout=5)
    except Exception:
        proc.kill()
    print(f"\n[RUNNER] Done in {time.time() - t_boot:.2f}s")

if __name__ == "__main__":
    main()
