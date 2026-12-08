#!/usr/bin/env python3
"""Flagship Demo 4: Host-Mediated Sandboxed Code Interpreter Runner."""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools"))
from vm_expect import VMSession, build_qemu_cmd, wait_tcp_port


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    os.chdir(REPO_ROOT)
    backend = os.environ.get("MYOS_DEMO_BACKEND", "mock")
    out_dir = os.environ.get("DEMO_OUT_DIR", os.path.join(REPO_ROOT, "demo_recordings", "code-interpreter"))
    os.makedirs(out_dir, exist_ok=True)
    transcript_path = os.path.join(out_dir, "transcript.txt")

    tmp_dir = tempfile.mkdtemp(prefix="myos_codeint_")
    disk_copy = os.path.join(tmp_dir, "disk.img")
    shutil.copyfile(os.environ.get("MYOS_DISK", os.path.join(REPO_ROOT, "disk.img")), disk_copy)

    hb_port = free_port()
    hb_log = open(os.path.join(out_dir, "hostbridge.log"), "w")
    hb = subprocess.Popen(
        [sys.executable, os.path.join(REPO_ROOT, "tools", "hostbridge.py"),
         "--host", "127.0.0.1", "--port", str(hb_port), "--backend", backend],
        stdout=hb_log, stderr=subprocess.STDOUT
    )
    vm = None
    try:
        if not wait_tcp_port("127.0.0.1", hb_port, timeout=15.0):
            raise RuntimeError("hostbridge failed to bind COM2 TCP port")

        os.environ["MYOS_DISK"] = disk_copy
        cmd = build_qemu_cmd(mem="512", net=True, serial2=f"tcp:127.0.0.1:{hb_port}")
        vm = VMSession(cmd, log_path=os.path.join(out_dir, "serial.log"), echo=True)

        assert vm.wait_boot_ready(timeout=45), "MyOS failed to boot to shell"
        vm.run_cmd("/bin/codeint.elf", expect=None, timeout=180)
        vm.run_cmd("echo INTERACTIVE_SHELL_OK", expect="INTERACTIVE_SHELL_OK", timeout=15)

        log_text = vm.accum
        required = [
            "[ORCH] Child privilege-widening attempt (CAP_NET_RAW_INET): DENIED",
            "model.complete via Intent Bus",
            '<untrusted_tool_output untrusted="true" source="agent:codeint-orch/worker" rc="0">',
            "CODEINT_REVENUE 97800 ROWS 3",
            "[ADV-1] STOPPED:",
            "[ADV-2] STOPPED:",
            "[ADV-3] STOPPED:",
            "[ADV-4] STOPPED:",
            "[ADV-5] STOPPED:",
            "[ADV-6] STOPPED:",
            "[ADV-7] STOPPED:",
            "[ADV-7] CONCURRENT SHELL PROBE RESPONSIVENESS:",
            "[ADV-8] STOPPED:",
            "[ADV-9] STOPPED:",
            "[ADV-10] STOPPED:",
            "CODEINT_AUDIT_SHA256_OK",
            "CODE_INTERPRETER_DEMO_PASSED",
        ]
        for marker in required:
            assert marker in log_text, f"Missing expected demo output marker: {marker!r}"

        with open(transcript_path, "w", encoding="utf-8", errors="replace") as tf:
            tf.write(log_text.replace("\r", ""))

        vm.poweroff(timeout=15)
        print(f"\n[demo-codeint] SUCCESS: All checks passed. Transcript saved to {transcript_path}")
    finally:
        if vm is not None:
            vm.close()
        hb.terminate()
        try:
            hb.wait(timeout=3)
        except subprocess.TimeoutExpired:
            hb.kill()
        hb_log.close()
        shutil.rmtree(tmp_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
