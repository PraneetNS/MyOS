#!/usr/bin/env python3
"""
tools/vm_expect.py - Event-driven expect harness for MyOS QEMU sessions.
Replaces fixed sleeps with select()-based wait-for-marker / prompt logic
(timeouts act strictly as safety nets). Supports KVM auto-detection,
per-session disk copies via MYOS_DISK, and optional extra QEMU args via
MYOS_QEMU_EXTRA.
"""

import argparse
import os
import re
import select
import shlex
import socket
import subprocess
import sys
import time

PROMPT_RE = re.compile(r"sh:/[^\r\n$]*\$ ")


def wait_tcp_port(host: str, port: int, timeout: float = 15.0) -> bool:
    """Wait until a TCP listener accepts connections (no blind fixed sleep)."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(0.25)
        try:
            s.connect((host, port))
            s.close()
            return True
        except OSError:
            s.close()
            # Short select-based backoff without time.sleep
            select.select([], [], [], 0.05)
    return False


def kvm_available() -> bool:
    if os.environ.get("MYOS_NO_KVM", "") in ("1", "true", "yes"):
        return False
    return os.path.exists("/dev/kvm") and os.access("/dev/kvm", os.R_OK | os.W_OK)


def build_qemu_cmd(
    disk=None,
    iso="myos.iso",
    mem="256",
    vga="std",
    net=False,
    bios=None,
    cpu=None,
    monitor_sock=None,
    serial2=None,
    extra=None,
    no_kvm=False,
):
    disk_path = disk or os.environ.get("MYOS_DISK", "disk.img")
    cmd = ["qemu-system-x86_64", "-vga", str(vga), "-m", str(mem)]
    if bios:
        cmd.extend(["-bios", bios])
    if net:
        cmd.extend(["-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"])
    cmd.extend([
        "-drive", f"if=none,id=d0,file={disk_path},format=raw",
        "-device", "virtio-blk-pci,drive=d0",
        "-cdrom", iso, "-boot", "d",
        "-serial", "stdio",
    ])
    if serial2:
        cmd.extend(["-serial", serial2])
    cmd.extend(["-display", "none", "-no-reboot"])
    if monitor_sock:
        cmd.extend(["-monitor", f"unix:{monitor_sock},server,nowait"])
    use_kvm = (not no_kvm) and kvm_available()
    if use_kvm:
        cmd.extend(["-enable-kvm", "-cpu", cpu if cpu else "host"])
    elif cpu:
        cmd.extend(["-cpu", cpu])
    env_extra = os.environ.get("MYOS_QEMU_EXTRA", "").strip()
    if env_extra:
        cmd.extend(shlex.split(env_extra))
    if extra:
        cmd.extend(extra)
    return cmd


class VMSession:
    def __init__(self, cmd, log_path=None, echo=True):
        self.cmd = cmd
        self.echo = echo
        self.log_file = open(log_path, "wb") if log_path else None
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            bufsize=0,
        )
        self.fd = self.proc.stdout.fileno()
        os.set_blocking(self.fd, False)
        self.accum = ""
        self.cursor = 0

    def _pump(self, wait_s=0.05):
        r, _, _ = select.select([self.fd], [], [], wait_s)
        if not r:
            return False
        got = False
        while True:
            try:
                chunk = os.read(self.fd, 65536)
            except (BlockingIOError, InterruptedError):
                break
            except OSError:
                break
            if not chunk:
                break
            got = True
            if self.log_file:
                self.log_file.write(chunk)
                self.log_file.flush()
            text = chunk.decode("utf-8", errors="ignore")
            self.accum += text
            if self.echo:
                sys.stdout.write(text)
                sys.stdout.flush()
        return got

    def drain(self, window=0.05):
        deadline = time.monotonic() + window
        while time.monotonic() < deadline:
            if not self._pump(0.02):
                break

    def wait_for(self, pattern, timeout=60.0, regex=False):
        rx = re.compile(pattern) if regex else None
        deadline = time.monotonic() + timeout
        while True:
            if rx is not None:
                m = rx.search(self.accum, self.cursor)
                if m:
                    self.cursor = m.end()
                    return m.group(0)
            else:
                idx = self.accum.find(pattern, self.cursor)
                if idx != -1:
                    self.cursor = idx + len(pattern)
                    return pattern
            if self.proc.poll() is not None:
                self._pump(0.01)
                if rx is not None:
                    m = rx.search(self.accum, self.cursor)
                    if m:
                        self.cursor = m.end()
                        return m.group(0)
                else:
                    idx = self.accum.find(pattern, self.cursor)
                    if idx != -1:
                        self.cursor = idx + len(pattern)
                        return pattern
                return None
            rem = deadline - time.monotonic()
            if rem <= 0:
                return None
            self._pump(min(0.05, rem))

    def wait_prompt(self, timeout=60.0):
        return self.wait_for(PROMPT_RE.pattern, timeout=timeout, regex=True) is not None

    def wait_boot_ready(self, timeout=60.0, wait_daemons=True):
        """Wait for initial shell prompt AND all init.conf daemons to finish registering."""
        required = ["reg model.complete", "reg mem.put", "reg fs.index_status", "reg net.status", "reg sys.time"] if wait_daemons else []
        deadline = time.monotonic() + timeout
        while True:
            has_prompt = PROMPT_RE.search(self.accum) is not None
            daemons_ok = all(m in self.accum for m in required)
            if has_prompt and daemons_ok:
                # Drain any immediately buffered trailing boot output, then sync cursor
                self.drain(0.05)
                self.cursor = len(self.accum)
                return True
            if self.proc.poll() is not None:
                self._pump(0.01)
                return False
            rem = deadline - time.monotonic()
            if rem <= 0:
                return False
            self._pump(min(0.05, rem))

    def send_raw(self, data: bytes):
        # Chunk writes <= 8 bytes so QEMU's 16-byte 16550A RX FIFO never overruns
        for i in range(0, len(data), 8):
            chunk = data[i : i + 8]
            self.proc.stdin.write(chunk)
            self.proc.stdin.flush()
            if i + 8 < len(data):
                self._pump(0.004)

    def send_line(self, line: str):
        self.send_raw((line + "\n").encode("utf-8"))

    def run_cmd(self, cmd: str, expect=None, timeout=60.0, wait_prompt=True):
        self.send_line(cmd)
        if expect is not None:
            if self.wait_for(expect, timeout=timeout) is None:
                raise TimeoutError(f"Timed out ({timeout}s) waiting for {expect!r} after `{cmd}`")
        if wait_prompt:
            if not self.wait_prompt(timeout=timeout):
                raise TimeoutError(f"Timed out ({timeout}s) waiting for shell prompt after `{cmd}`")

    def poweroff(self, timeout=15.0):
        try:
            self.send_line("poweroff")
        except Exception:
            pass
        self.wait_exit(timeout=timeout)

    def reboot_and_exit(self, timeout=15.0):
        try:
            self.send_line("reboot")
        except Exception:
            pass
        self.wait_exit(timeout=timeout)

    def wait_exit(self, timeout=15.0):
        eff_timeout = max(timeout, 45.0) if not kvm_available() else timeout
        deadline = time.monotonic() + eff_timeout
        while self.proc.poll() is None and time.monotonic() < deadline:
            self._pump(0.05)
        self._pump(0.02)
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except Exception:
                self.proc.kill()
                self.proc.wait()
            raise TimeoutError(f"QEMU did not exit cleanly within {eff_timeout}s during poweroff/reboot")

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=2)
            except Exception:
                self.proc.kill()
                self.proc.wait()
        self._pump(0.02)
        if self.log_file:
            self.log_file.close()
            self.log_file = None


def run_script_directives(vm: VMSession, script_text: str, default_timeout: float):
    """
    Execute simple line-oriented expect directives:
      BOOT [timeout]
      CMD <shell command>
      CMD_T <timeout> <shell command>
      CMD_EXPECT <timeout> <marker> || <shell command>
      SEND_LINE <command>        (send without waiting for prompt)
      SEND_CTRL <c|z|d|\\>
      WAIT <timeout> <literal marker>
      WAIT_RE <timeout> <regex>
      WAIT_PROMPT [timeout]
      EXIT_RESPAWN [timeout]
      POWEROFF [timeout]
      REBOOT [timeout]
    """
    booted = False
    for raw_line in script_text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if line == "BOOT" or line.startswith("BOOT "):
            parts = line.split()
            t = float(parts[1]) if len(parts) > 1 else 45.0
            if not vm.wait_boot_ready(timeout=t, wait_daemons=True):
                req = ["reg model.complete", "reg mem.put", "reg fs.index_status", "reg net.status", "reg sys.time"]
                has_p = PROMPT_RE.search(vm.accum) is not None
                miss = [m for m in req if m not in vm.accum]
                tail = vm.accum[-800:].replace("\r", "\\r")
                raise TimeoutError(f"VM did not reach boot+daemons ready within {t}s (has_prompt={has_p}, missing={miss})\nTAIL:\n{tail}")
            booted = True
            continue
        if line == "BOOT_SHELL" or line.startswith("BOOT_SHELL "):
            parts = line.split()
            t = float(parts[1]) if len(parts) > 1 else 45.0
            if not vm.wait_boot_ready(timeout=t, wait_daemons=False):
                raise TimeoutError(f"VM did not reach shell prompt within {t}s")
            booted = True
            continue
        if not booted:
            if not vm.wait_boot_ready(timeout=45.0, wait_daemons=True):
                raise TimeoutError("VM did not reach boot+daemons ready within 45s")
            booted = True
        if line.startswith("CMD "):
            vm.run_cmd(line[4:], timeout=default_timeout)
        elif line.startswith("CMD_T "):
            rest = line[6:].strip()
            t_str, cmd = rest.split(" ", 1)
            vm.run_cmd(cmd, timeout=float(t_str))
        elif line.startswith("CMD_EXPECT "):
            rest = line[11:].strip()
            left, cmd = rest.split(" || ", 1)
            t_str, marker = left.split(" ", 1)
            vm.run_cmd(cmd, expect=marker, timeout=float(t_str))
        elif line.startswith("SEND_LINE "):
            vm.send_line(line[10:])
        elif line == "SEND_ENTER":
            vm.send_raw(b"\n")
        elif line.startswith("SEND_CTRL "):
            ch = line[10:].strip().lower()
            ctrl_map = {"c": b"\x03", "z": b"\x1a", "d": b"\x04", "\\": b"\x1c", "quit": b"\x1c"}
            vm.send_raw(ctrl_map[ch])
        elif line.startswith("WAIT "):
            t_str, marker = line[5:].split(" ", 1)
            if vm.wait_for(marker, timeout=float(t_str)) is None:
                raise TimeoutError(f"Timed out ({t_str}s) waiting for {marker!r}")
        elif line.startswith("WAIT_RE "):
            t_str, pat = line[8:].split(" ", 1)
            if vm.wait_for(pat, timeout=float(t_str), regex=True) is None:
                raise TimeoutError(f"Timed out ({t_str}s) waiting for regex {pat!r}")
        elif line == "WAIT_PROMPT" or line.startswith("WAIT_PROMPT "):
            parts = line.split()
            t = float(parts[1]) if len(parts) > 1 else default_timeout
            if not vm.wait_prompt(timeout=t):
                raise TimeoutError(f"Timed out ({t}s) waiting for prompt")
        elif line == "EXIT_RESPAWN" or line.startswith("EXIT_RESPAWN "):
            parts = line.split()
            t = float(parts[1]) if len(parts) > 1 else 20.0
            vm.send_line("exit")
            if vm.wait_for("respawning sh.elf", timeout=t) is None:
                raise TimeoutError("Timed out waiting for respawning sh.elf")
            if not vm.wait_prompt(timeout=t):
                raise TimeoutError("Timed out waiting for respawned prompt")
        elif line == "POWEROFF" or line.startswith("POWEROFF "):
            parts = line.split()
            t = float(parts[1]) if len(parts) > 1 else 20.0
            vm.poweroff(timeout=t)
        elif line == "REBOOT" or line.startswith("REBOOT "):
            parts = line.split()
            t = float(parts[1]) if len(parts) > 1 else 20.0
            vm.reboot_and_exit(timeout=t)
        elif line == "EXIT" or line.startswith("EXIT "):
            vm.send_line("exit")
            vm.wait_for("respawning sh.elf", timeout=10.0)
        else:
            raise ValueError(f"Unknown vm_expect directive: {line!r}")


def main():
    ap = argparse.ArgumentParser(description="Event-driven QEMU expect runner for MyOS")
    ap.add_argument("--disk", default=None)
    ap.add_argument("--iso", default="myos.iso")
    ap.add_argument("--mem", default="256")
    ap.add_argument("--vga", default="std")
    ap.add_argument("--net", action="store_true")
    ap.add_argument("--bios", default=None)
    ap.add_argument("--cpu", default=None)
    ap.add_argument("--serial2", default=None)
    ap.add_argument("--log", default=None)
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--no-kvm", action="store_true")
    ap.add_argument("--timeout", type=float, default=90.0)
    ap.add_argument("--wait-port", default=None, help="host:port to wait for instead of running VM")
    args = ap.parse_args()

    if args.wait_port:
        h, p = args.wait_port.split(":")
        ok = wait_tcp_port(h, int(p), timeout=args.timeout)
        sys.exit(0 if ok else 1)

    script_text = sys.stdin.read()
    cmd = build_qemu_cmd(
        disk=args.disk,
        iso=args.iso,
        mem=args.mem,
        vga=args.vga,
        net=args.net,
        bios=args.bios,
        cpu=args.cpu,
        serial2=args.serial2,
        no_kvm=args.no_kvm,
    )
    vm = VMSession(cmd, log_path=args.log, echo=not args.quiet)
    rc = 0
    try:
        run_script_directives(vm, script_text, args.timeout)
    except Exception as e:
        sys.stderr.write(f"[vm_expect] ERROR: {e}\n")
        rc = 1
    finally:
        vm.close()
    sys.exit(rc)


if __name__ == "__main__":
    main()
