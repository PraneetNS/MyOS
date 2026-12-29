#!/usr/bin/env python3
"""USB: xHCI, hub, keyboard, mouse, tablet, storage, hot plug and unplug, and a machine without USB."""

import json
import os
import re
import socket
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import SLOW, KernelVM  # noqa: E402
from test_mount import romfs  # noqa: E402

MB = 1024 * 1024
BAD = ("PAGE FAULT", "PANIC", "controller failed", "cannot be stopped", "no interrupts, polling", "stays reserved")


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(20)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "error" in r:
                raise AssertionError(f"{name} {args}: {r['error']}")
            if "return" in r:
                return r["return"]

    def hmp(self, line):
        out = self.cmd("human-monitor-command", **{"command-line": line})
        if "rror" in out:
            raise AssertionError(f"{line}: {out}")
        return out

    def type(self, text):
        names = {" ": "spc", "\n": "ret", "/": "slash", ".": "dot", ">": "shift-dot", "-": "minus", "_": "shift-minus"}
        for c in text:
            self.hmp("sendkey " + names.get(c, "shift-" + c.lower() if c.isupper() else c) + " 20")
            time.sleep(0.05 * SLOW)

    def clear_line(self):
        """Drop what was typed at the shell while a program recorded the keys"""
        self.hmp("sendkey ctrl-c")
        time.sleep(0.4 * SLOW)

    def send(self, *events):
        self.cmd("input-send-event", events=list(events))
        time.sleep(0.05 * SLOW)


def absolute(x, y):
    return [{"type": "abs", "data": {"axis": a, "value": v}} for a, v in (("x", x), ("y", y))]


def button(name, down):
    return {"type": "btn", "data": {"button": name, "down": down}}


def key(name, down):
    return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}


def wait(vm, text, count=1, timeout=15):
    """Until the console showed text count times since the start"""
    end = time.monotonic() + timeout * SLOW
    while vm.console.count(text) < count:
        vm.vm.drain(0.1)
        if time.monotonic() > end:
            raise AssertionError(f"no {text!r} (x{count}); tail:\n{vm.console[-2500:]}")


def healthy(vm):
    for b in BAD:
        if b in vm.console:
            raise AssertionError(f"{b!r} in:\n{vm.console[-4000:]}")


def events(vm, qmp, device, act, seconds=2):
    """(type, code, value) of all input events while act() runs, read by a program in the VM"""
    qmp_start = len(vm.console)
    # The device is open before it says so, and keeps the events until cat reads them
    vm.vm.send_line(f"/bin/ash -c 'exec 3< /dev/input/{device} ; echo EV-\"\"OPEN ; timeout {seconds} cat <&3 > /tmp/ev' ; "
                    "/usr/bin/od -An -v -tx1 /tmp/ev ; echo 'E'V-END")
    end = time.monotonic() + 30 * SLOW
    while "EV-OPEN" not in vm.console[qmp_start:]:
        vm.vm.drain(0.05)
        if time.monotonic() > end:
            raise AssertionError(f"cannot open {device}; tail:\n" + vm.console[-2000:])
    act()
    end = time.monotonic() + (seconds + 15) * SLOW
    while "EV-END" not in vm.console[qmp_start:]:
        vm.vm.drain(0.1)
        if time.monotonic() > end:
            raise AssertionError("no events; tail:\n" + vm.console[-2000:])
    raw = b"".join(bytes.fromhex(m.group(0)) for m in
                   re.finditer(r"(?m)^( [0-9a-f]{2})+$", vm.console[qmp_start:]))
    out = []
    for i in range(0, len(raw) - 11, 12):
        kind = int.from_bytes(raw[i + 4:i + 6], "little")
        if kind:
            out.append((kind, int.from_bytes(raw[i + 6:i + 8], "little"),
                        int.from_bytes(raw[i + 8:i + 12], "little", signed=True)))
    return out


def cursor(evs, w, h):
    """Where a pointer that stays on the screen ends up"""
    x, y = w // 2, h // 2
    for kind, code, v in evs:
        if kind == 2 and code == 0:
            x = min(max(x + v, 0), w - 1)
        if kind == 2 and code == 1:
            y = min(max(y + v, 0), h - 1)
    return x, y


def main():
    data = bytes((i * 7 + i // 253) & 0xFF for i in range(300000))
    with tempfile.TemporaryDirectory() as tmp:
        stick, rom, big, src = (os.path.join(tmp, n) for n in ("stick.img", "rom.img", "4k.img", "src.bin"))
        with open(stick, "wb") as f:
            f.truncate(8 * MB)
            f.seek(MB)
            f.write(data)
        with open(rom, "wb") as f:
            f.write(romfs({"hello.txt": b"hello from usb\n", "big.bin": data}))
        with open(big, "wb") as f:
            f.truncate(4 * MB)
        with open(src, "wb") as f:
            f.write(data)
        sock = os.path.join(tmp, "qmp")
        base = ["-qmp", f"unix:{sock},server,nowait"]

        def drive(name, path, extra=""):
            return ["-drive", f"if=none,id={name},file={path},format=raw{extra}"]

        with KernelVM({"/home/src.bin": src}, base + [
                "-device", "qemu-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0,port=1,id=kbd",
                "-device", "usb-mouse,bus=xhci.0,port=2,id=mouse",
                *drive("d1", stick), "-device", "usb-storage,bus=xhci.0,port=3,drive=d1,id=stick"]) as vm:
            qmp = Qmp(sock)
            for text in ("[usb] keyboard ready", "[usb] mouse ready", "sda: 8 MB"):
                wait(vm, text)

            # Storage: guest reads what the host wrote, the host sees what the guest wrote
            vm.check("dd if=/dev/sda of=/tmp/a bs=4096 skip=256 count=74 ; "
                     "/usr/bin/cmp -n 300000 /tmp/a /home/src.bin ; echo RC=$?", "RC=0")
            vm.check("dd if=/home/src.bin of=/dev/sda bs=1000 seek=3 ; sync ; echo RC=$?", "RC=0")
            with open(stick, "rb") as f:
                got = f.read(3000 + len(data))
            if got != bytes(3000) + data:
                raise AssertionError("the image differs from what the guest wrote")

            # Keyboard: raw events, then typing into a program on the text console
            evs = events(vm, qmp, "kbd0", lambda: qmp.type("aB"))
            if evs != [(1, 30, 1), (1, 30, 0), (1, 42, 1), (1, 48, 1), (1, 42, 0), (1, 48, 0)] and \
               evs != [(1, 30, 1), (1, 30, 0), (1, 42, 1), (1, 48, 1), (1, 48, 0), (1, 42, 0)]:
                raise AssertionError(f"key events {evs}")
            qmp.clear_line()
            qmp.type("echo typed-By_usb > /tmp/typed\n")
            time.sleep(0.5 * SLOW)
            vm.check("cat /tmp/typed", "typed-By_usb")
            # A held key repeats: 500 ms, then about 11 a second. 1.5 s give 1 + 11 presses.
            evs = events(vm, qmp, "kbd0", lambda: qmp.hmp("sendkey x 1500"), 3)
            presses = evs.count((1, 45, 1))
            if evs.count((1, 45, 0)) != 1 or evs[-1] != (1, 45, 0) or not 6 <= presses <= 14:
                raise AssertionError(f"repeat: {evs}")
            qmp.clear_line()

            # Mouse
            evs = events(vm, qmp, "mouse0", lambda: (qmp.hmp("mouse_move 40 -25"), qmp.hmp("mouse_button 1"),
                                                     time.sleep(0.1), qmp.hmp("mouse_button 0"),
                                                     qmp.hmp("mouse_move 0 0 1")))
            sums = [sum(v for k, c, v in evs if (k, c) == (2, code)) for code in (0, 1)]
            if sums != [40, -25] or [v for k, c, v in evs if (k, c) == (1, 0x110)] != [1, 0] or \
               not any((k, c) == (2, 8) for k, c, v in evs):
                raise AssertionError(f"mouse events {evs}")

            # Tablet, plugged in at run time (full speed): absolute positions become motion
            qmp.hmp("device_add usb-tablet,bus=xhci.0,port=4,id=tab,usb_version=1")
            wait(vm, "[usb] absolute pointer ready")
            evs = events(vm, qmp, "mouse0", lambda: (qmp.send(*absolute(0x4000, 0x2000)),
                                                     qmp.send(*absolute(0x6000, 0x6000), button("left", True)),
                                                     qmp.send(button("left", False))))
            m = re.search(r"(\d{3,4})x(\d{3,4})", vm.console)
            w, h = (int(m.group(1)), int(m.group(2))) if m else (1024, 768)
            down, up = evs.index((1, 0x110, 1)), evs.index((1, 0x110, 0))
            x, y = cursor(evs[:down], w, h)
            if abs(x - w * 3 // 4) > 1 or abs(y - h * 3 // 4) > 1 or up < down:
                raise AssertionError(f"tablet: pointer at {x},{y} of {w}x{h}: {evs}")
            qmp.hmp("device_del tab")
            wait(vm, "[usb] device 0627:0001 removed")

            # Unplug while mounted: errors, no crash, umount works, then the disk disappears
            vm.run("mkdir /mnt")
            for round_ in range(3):
                qmp.hmp(f"drive_add 0 if=none,id=r{round_},file={rom},format=raw,readonly=on")
                qmp.hmp(f"device_add usb-storage,bus=xhci.0,port=4,drive=r{round_},id=rom")
                wait(vm, "[block] sdb: ", round_ + 1)
                vm.check("mount /dev/sdb /mnt ; cat /mnt/hello.txt", "hello from usb")
                qmp.hmp("device_del rom")
                wait(vm, "[usb] device 46f4:0001 removed", round_ + 1)
                vm.check("/usr/bin/cat /mnt/hello.txt ; /usr/bin/cat /mnt/big.bin > /tmp/x ; echo RC=$?", "I/O error", absent=("hello from", "RC=0"))
                vm.check("/usr/bin/dd if=/dev/sdb of=/tmp/x count=1 ; cat /proc/partitions", "sdb", "I/O error")
                vm.check("umount /mnt ; echo RC=$?", "RC=0")
                time.sleep(1.2 * SLOW)
                vm.check("cat /proc/partitions", "sda", absent=("sdb",))

            # Unplug in the middle of transfers
            vm.vm.send_line("/usr/bin/dd if=/dev/sda of=/dev/null bs=4096 ; /usr/bin/dd if=/dev/zero of=/dev/sda bs=4096 ; echo 'D'ONE-IO")
            time.sleep(0.15)
            qmp.hmp("device_del stick")
            wait(vm, "DONE-IO")
            time.sleep(1.2 * SLOW)
            vm.check("cat /proc/partitions", absent=("sda",))

            # Unplug the keyboard with a key held down: it is released
            evs = events(vm, qmp, "kbd0", lambda: (qmp.send(key("z", True)), time.sleep(0.2), qmp.hmp("device_del kbd")))
            if evs[-2:] != [(1, 44, 1), (1, 44, 0)]: # older keys can still be queued
                raise AssertionError(f"unplugged with a key held: {evs}")
            qmp.clear_line()

            # A hub with devices behind it, then all of them gone at once
            qmp.hmp("device_add usb-hub,bus=xhci.0,port=1,id=hub")
            wait(vm, "[usb] hub with 8 ports")
            qmp.hmp("device_add usb-kbd,bus=xhci.0,port=1.2,id=kbd2")
            wait(vm, "[usb] keyboard ready", 2)
            qmp.hmp(f"drive_add 0 if=none,id=d4k,file={big},format=raw")
            qmp.hmp("device_add usb-bot,bus=xhci.0,port=1.3,id=bot")
            qmp.hmp("device_add scsi-hd,bus=bot.0,scsi-id=0,lun=0,drive=d4k,logical_block_size=4096,physical_block_size=4096")
            qmp.hmp("qom-set /machine/peripheral/bot attached true")
            wait(vm, "] sda: 4 MB")
            vm.check("dd if=/home/src.bin of=/dev/sda bs=1000 seek=5 ; sync ; echo RC=$?", "RC=0")
            with open(big, "rb") as f:
                if f.read(5000 + len(data)) != bytes(5000) + data:
                    raise AssertionError("4K sectors: the image differs from what the guest wrote")
            evs = events(vm, qmp, "kbd0", lambda: qmp.type("q"))
            if evs[-2:] != [(1, 16, 1), (1, 16, 0)]:
                raise AssertionError(f"keyboard behind the hub: {evs}")
            qmp.clear_line()
            qmp.hmp("device_del kbd2")
            wait(vm, "[usb] device 0627:0001 removed", 3)
            qmp.hmp("device_del hub")
            wait(vm, "[usb] device 0409:55aa removed")
            time.sleep(1.2 * SLOW)
            vm.check("cat /proc/partitions", "vda", absent=("sda",))
            vm.check("ps", absent=("usb",))
            # The USB thread survives a kill of everything
            vm.vm.send_line("kill -9 -1")
            wait(vm, "respawned sh.elf", vm.console.count("respawned sh.elf") + 1)
            qmp.hmp("device_add usb-mouse,bus=xhci.0,port=4,id=mouse2,usb_version=1")
            wait(vm, "[usb] mouse ready", 2)
            healthy(vm)
            start = time.monotonic()
            vm.poweroff()
            if time.monotonic() - start > 10 * SLOW:
                raise AssertionError("slow shutdown")

        # Without a controller nothing changes
        with KernelVM() as vm:
            vm.check("cat /proc/partitions", "vda", absent=("sd",))
            if "[usb]" in vm.console or "[xhci]" in vm.console:
                raise AssertionError("USB messages without a USB controller")
            healthy(vm)
            vm.poweroff()
    print("ALL USB TESTS PASSED")


if __name__ == "__main__":
    main()
