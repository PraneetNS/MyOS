#!/usr/bin/env python3
"""Drive the MyOS desktop in QEMU: real mouse and keyboard input, screenshots, accessibility trees."""

import json
import os
import re
import struct
import sys
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from qmon import QemuMonitor  # noqa: E402
from vm_expect import VMSession, build_qemu_cmd, kvm_available  # noqa: E402

SLOW = 1 if kvm_available() else 5 # software emulation, as on CI

KEYS = {" ": "spc", "\n": "ret", ".": "dot", ",": "comma", "/": "slash", "-": "minus", "'": "apostrophe",
        "=": "equal", ";": "semicolon", "?": "shift-slash", "_": "shift-minus", ":": "shift-semicolon",
        "!": "shift-1", "$": "shift-4", "+": "shift-equal", ">": "shift-dot", "|": "shift-backslash", "(": "shift-9", ")": "shift-0",
        "[": "bracket_left", "]": "bracket_right"}


class DesktopVM:
    def __init__(self, work, disk, serial2=None, mem="512", iso="myos-desktop.iso"):
        self.work = work
        sock = os.path.join(work, "mon.sock")
        cmd = build_qemu_cmd(disk=disk, iso=os.path.join(HERE, "..", iso), mem=mem, monitor_sock=sock, serial2=serial2)
        self.vm = VMSession(cmd, log_path=os.path.join(work, "serial.log"), echo=False)
        if not self.vm.wait_boot_ready(timeout=180):
            raise AssertionError("did not boot; tail:\n" + self.vm.accum[-1500:])
        self.mon = QemuMonitor(sock)
        self.x = self.y = None
        self.marks = 0

    def run(self, cmd, timeout=40):
        """Run a command in the serial shell. Its output may contain a prompt, so a marker ends it."""
        start = self.vm.cursor = len(self.vm.accum)
        self.marks += 1
        end = f"END-{self.marks}-"
        # Quoted, so that the echoed command line itself never matches
        self.vm.send_line(cmd + " ; echo 'E'" + end[1:])
        if self.vm.wait_for(end, timeout=timeout * SLOW) is None:
            raise AssertionError(f"no answer to `{cmd}` in {timeout}s; tail:\n{self.vm.accum[-800:]}")
        return self.vm.accum[start:].replace("\r", "")

    def until(self, what, check, timeout=25):
        """Poll check() until it returns something true."""
        end = time.monotonic() + timeout * SLOW
        while True:
            got = check()
            if got:
                return got
            if time.monotonic() > end:
                raise AssertionError(f"timed out: {what}; windows: {self.windows()}")
            time.sleep(0.3)

    def windows(self):
        """{app: (id, title, x, y, w, h, state, focused)}; the last window of each app wins"""
        found = {}
        for line in self.run("wmctl list").splitlines():
            if not line.startswith("ID ") or '" APP "' not in line:
                continue
            title, rest = line.split(' TITLE "', 1)[1].rsplit('" APP "', 1)
            app, rest = rest.split('" ', 1)
            f = rest.split()
            found[app] = (int(line.split()[1]), title, int(f[3]), int(f[5]), int(f[7]), int(f[9]), f[11], f[13] == "1")
        return found

    def window(self, app):
        """One window from windows(). Kernel messages share the console and can hide a line, so retry."""
        return self.until(f"window of {app}", lambda: self.windows().get(app), timeout=5)

    def tree(self, app):
        """The accessibility tree of an app window as text"""
        wid = self.window(app)[0]
        for _ in range(4):
            for line in self.run("intentctl call ui.get_tree '{\"window\":%d}'" % wid).splitlines():
                if line.startswith('{"tree"'):
                    try:
                        return json.loads(line)["tree"]
                    except ValueError:
                        pass # a kernel message landed inside the line; ask again
        return ""

    def act(self, app, name, action="click", text=None):
        """Use a control by name through the accessibility tree"""
        for _ in range(4): # the screen may change between reading and acting
            tree = self.tree(app)
            m = re.search(r'\[(\d+)\] \w+ "%s"' % re.escape(name), tree)
            if m:
                req = {"window": self.window(app)[0], "node": int(m.group(1)), "action": action}
                if text is not None:
                    req["args"] = {"text": text}
                if '"ok":true' in self.run("intentctl call ui.act '%s'" % json.dumps(req)):
                    return
            self.settle(0.3)
        raise AssertionError(f"could not use {name!r} in {app}:\n{tree[:1500]}")

    def move(self, x, y):
        if self.x is None:
            for _ in range(8):
                self.mon.cmd("mouse_move -200 -200", wait=0.02)
            self.x = self.y = 0
        while (self.x, self.y) != (x, y):
            dx = max(-100, min(100, x - self.x))
            dy = max(-100, min(100, y - self.y))
            self.mon.cmd(f"mouse_move {dx} {dy}", wait=0.02)
            self.x += dx
            self.y += dy
        time.sleep(0.1)

    def click(self, x, y):
        self.move(x, y)
        self.mon.cmd("mouse_button 1", wait=0.08)
        self.mon.cmd("mouse_button 0", wait=0.15)

    def key(self, name):
        self.mon.cmd(f"sendkey {name}", wait=0.05)

    def type(self, text):
        for c in text:
            self.key(KEYS.get(c) or (f"shift-{c.lower()}" if c.isupper() else c))

    def shot(self, name):
        """Save the screen as PNG and return (width, height, rgb bytes)"""
        ppm = os.path.join(self.work, name + ".ppm")
        self.mon.screendump(ppm)
        with open(ppm, "rb") as f:
            data = f.read()
        os.remove(ppm)
        _, size, _, px = data.split(b"\n", 3)
        w, h = map(int, size.split())
        raw = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))

        def chunk(tag, body):
            return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))
        with open(os.path.join(self.work, name + ".png"), "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
        return w, h, px

    def dialog(self):
        """Wait until the window manager shows its approval dialog and takes an answer. Returns where "Allow once" is."""
        def shown():
            w, h, px = self.shot("dialog")
            left, top = (w - 460) // 2, (h - 240) // 2
            at = ((top + 197) * w + left + 156) * 3 # inside the button, beside its text
            return px[at:at + 3] == b"\x4f\x6b\xed" and (left + 215, top + 197)
        place = self.until("approval dialog", shown)
        time.sleep(0.6 * SLOW) # a new dialog accepts no Allow for 0.4 s
        return place

    @staticmethod
    def settle(seconds):
        """Let the screen catch up where there is no state to wait for"""
        time.sleep(seconds * SLOW)

    def close(self):
        self.vm.close()
