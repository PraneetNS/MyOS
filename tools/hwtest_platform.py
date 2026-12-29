#!/usr/bin/env python3
"""ACPI power off and reset, the entropy device, and AC97 sound compared with what QEMU recorded."""

import array
import fcntl
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402

NONE = ["-nic", "none"]


def need(cond, text):
    if not cond:
        raise AssertionError(text)


def healthy(vm):
    need(not re.search(r"PANIC|PAGE FAULT|\*\*\*", vm.console), vm.console[-3000:])


def test_acpi_tables(tmp):
    """The table code on the host, with damaged tables"""
    exe = os.path.join(tmp, "acpi_test")
    subprocess.run(["gcc", "-g", "-w", "-fsanitize=address,undefined", "-fno-sanitize=alignment", "-fno-sanitize-recover",
                    os.path.join(HERE, "acpi_host_test.c"), "-o", exe], check=True)
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    need(r.returncode == 0 and "ok" in r.stdout, r.stdout + r.stderr[-3000:])


def test_power(machine):
    """QEMU must end by itself, and by the way of the tables, not of the fallbacks"""
    extra = ["-machine", machine] + NONE
    with KernelVM(extra=extra) as vm:
        need("[acpi] FACP" in vm.console and "[acpi] DSDT" in vm.console, "tables are not in the boot log")
        need("[acpi] power off: S5 type" in vm.console, "no S5")
        vm.poweroff() # raises an error when QEMU does not end
        need(vm.vm.proc.returncode == 0, f"QEMU ended with {vm.vm.proc.returncode}")
        need("[acpi] power off through port" in vm.console, "not through ACPI")
        need("did not power off" not in vm.console, "ACPI had no effect")
    with KernelVM(extra=extra) as vm:
        has_register = "[acpi] reset register" in vm.console
        need(has_register or machine != "q35", "q35 has a reset register")
        vm.vm.reboot_and_exit(timeout=20) # -no-reboot turns a reset into an exit
        need(("[acpi] reset through" in vm.console) == has_register, "wrong way to reset")
        need(("keyboard controller" in vm.console) != has_register, "the reset register had no effect")


def test_no_devices():
    """No ACPI, no sound, no entropy device"""
    with KernelVM(extra=["-machine", "pc,acpi=off"] + NONE) as vm:
        need("[acpi] no tables found" in vm.console, "ACPI tables found, but there are none")
        need(not re.search(r"\[(ac97|virtio_rng)\]", vm.console), "a driver found a device that is not there")
        vm.check("ls /dev", "urandom", absent=("dsp",))
        vm.check("beep", "no sound card")
        vm.check("play /etc/init.conf", "not a WAV file")
        healthy(vm)


def urandom(vm):
    return re.search(r"\b[0-9a-f]{64}\b", vm.run("/usr/bin/dd if=/dev/urandom bs=64 count=1 2>/dev/null | /usr/bin/sha256sum")).group(0)


def test_rng(tmp):
    """The host always sends the same bytes. They must be used, and must not decide the output."""
    outputs = []
    for boot in range(2):
        fifo = os.path.join(tmp, f"rng{boot}")
        os.mkfifo(fifo)
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        sent, stop = [0], threading.Event()

        def feed():
            while not stop.is_set():
                try:
                    sent[0] += os.write(fd, b"A" * 64)
                except BlockingIOError:
                    time.sleep(0.01)

        def used():
            """Bytes that QEMU has taken out of the pipe"""
            total, waiting = sent[0], array.array("i", [0])
            fcntl.ioctl(fd, termios.FIONREAD, waiting)
            return total - waiting[0]

        thread = threading.Thread(target=feed, daemon=True)
        thread.start()
        try:
            with KernelVM(extra=NONE + ["-object", f"rng-random,id=r0,filename={fifo}", "-device", "virtio-rng-pci,rng=r0"]) as vm:
                need("[virtio_rng] entropy device, 64 bytes mixed in" in vm.console, "device not used at boot")
                outputs += [urandom(vm), urandom(vm)]
                before = used()
                for _ in range(10): # a request that is still under way when the next key is made serves both
                    vm.run("/usr/bin/dd if=/dev/urandom of=/dev/null bs=65536 count=10")
                    time.sleep(0.2)
                    got = used() - before
                    if got >= 5 * 64:
                        break
                need(got >= 5 * 64, f"new keys took only {got} bytes from the host")
                healthy(vm)
        finally:
            stop.set()
            thread.join()
            os.close(fd)
    need(len(set(outputs)) == 4, f"the same random numbers twice: {outputs}")


def wav(samples, channels, rate, bits):
    data = struct.pack(f"<{len(samples)}h", *samples) if bits == 16 else bytes(samples)
    return (b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " +
            struct.pack("<IHHIIHH", 16, 1, channels, rate, rate * channels * bits // 8, channels * bits // 8, bits) +
            b"data" + struct.pack("<I", len(data)) + data)


def recorded(path):
    raw = open(path, "rb").read()
    n = (len(raw) - 44) // 4 * 2
    s = struct.unpack(f"<{n}h", raw[44:44 + 2 * n])
    return list(s[::2]), list(s[1::2])


def segments(left, right, silence=100):
    """Parts between longer silences, without them, as (left, right)"""
    out, start, quiet = [], None, 0
    for i, v in enumerate(zip(left, right)):
        if v != (0, 0):
            if start is None:
                start = i
            quiet, last = 0, i
        elif start is not None:
            quiet += 1
            if quiet == silence:
                out.append((left[start:last + 1], right[start:last + 1]))
                start = None
    if start is not None:
        out.append((left[start:last + 1], right[start:last + 1]))
    return out


def same_sound(got, want, name):
    """Equal up to one volume factor: QEMU applies the mixer setting. 2 of 32768 is rounding."""
    need(len(got) == len(want), f"{name}: {len(got)} samples recorded, {len(want)} played")
    k = sum(g * w for g, w in zip(got, want)) / sum(w * w for w in want)
    worst = max(abs(g - k * w) for g, w in zip(got, want))
    need(0.5 < k <= 1.01 and worst <= 2, f"{name}: volume {k}, largest difference {worst}")


def test_sound(tmp):
    rate = 48000
    # Longer than the 30 buffers of 4 KB that the driver queues, with different channels, never silent
    n = rate * 2 + 1234
    left = [int(9000 * math.sin(i * i / 9e5) + 3000 * math.sin(i / 7)) or 1 for i in range(n)]
    right = [((i * 7919) % 20011) - 10005 or 1 for i in range(n)]
    low = [128 + (int(100 * math.sin(i / 5)) or 1) for i in range(12000)] # 8-bit, mono, 24 kHz
    files = {"a.wav": wav([x for p in zip(left, right) for x in p], 2, rate, 16), "b.wav": wav(low, 1, 24000, 8),
             "cut.wav": wav([1] * 100, 2, rate, 16)[:60], "odd.wav": wav([1] * 100, 2, rate, 16).replace(b"\x10\0data", b"\x18\0data")}
    host = {}
    for name, data in files.items():
        host["/home/" + name] = os.path.join(tmp, name)
        with open(host["/home/" + name], "wb") as f:
            f.write(data)
    out = os.path.join(tmp, "out.wav")
    extra = NONE + ["-audiodev", f"wav,id=a,path={out},out.frequency=48000", "-device", "AC97,audiodev=a"]
    with KernelVM(host, extra=extra) as vm:
        need("[ac97] /dev/dsp" in vm.console, "no sound card found")
        vm.check("ls /dev", "dsp")
        vm.check("play /home/a.wav ; echo RC=$?", "RC=0")
        vm.check("play /home/b.wav ; echo RC=$?", "RC=0")
        vm.check("beep 1000 250 ; echo RC=$?", "RC=0")
        vm.check("play /home/odd.wav", "only 8 or 16-bit")
        vm.run("play /home/cut.wav")
        healthy(vm)
        vm.poweroff()
    parts = segments(*recorded(out))
    need(len(parts) >= 3, f"{len(parts)} sounds recorded")
    same_sound(parts[0][0], left, "stereo file, left")
    same_sound(parts[0][1], right, "stereo file, right")
    want = [(v - 128) * 256 for v in low for _ in range(2)]
    same_sound(parts[1][0], want, "mono file, left")
    same_sound(parts[1][1], want, "mono file, right")
    tone = parts[2][0]
    rising = sum(a < 0 <= b for a, b in zip(tone, tone[1:]))
    need(abs(len(tone) - 12000) < 10 and abs(rising - 249) <= 1, f"beep: {len(tone)} samples, {rising} periods")


def main():
    with tempfile.TemporaryDirectory(dir="/var/tmp") as tmp, ThreadPoolExecutor(2) as pool:
        tests = {"ACPI tables": (test_acpi_tables, tmp), "sound": (test_sound, tmp), "power pc": (test_power, "pc"),
                 "power q35": (test_power, "q35"), "no devices": (test_no_devices,), "entropy": (test_rng, tmp)}
        jobs = {n: pool.submit(*t) for n, t in tests.items() if not sys.argv[1:] or n in sys.argv[1:]}
        failed = 0
        for name, job in jobs.items():
            try:
                job.result()
                print("ok:", name, flush=True)
            except Exception as e:
                failed += 1
                print(f"FAILED: {name}: {type(e).__name__} {e}", flush=True)
    if failed:
        sys.exit(1)
    print("ALL PLATFORM TESTS PASSED")


if __name__ == "__main__":
    main()
