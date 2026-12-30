#!/usr/bin/env python3
"""
End-to-end test of the desktop: shell, apps, sandbox, assistant and approvals.
Two VMs run side by side: one with a (fake) model, one without.

Usage: test_desktop.py [--disk disk.img] [--shots DIR]
Needs musl-gcc and tools/myos-gcc, and myos-desktop.iso from `make myos-desktop.iso`.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from desktop_vm import DesktopVM  # noqa: E402
from fake_claude import FakeClaude  # noqa: E402
from vm_expect import wait_tcp_port  # noqa: E402


def check(ok, why):
    if not ok:
        raise AssertionError(why)


def disk_copy(disk, work):
    os.makedirs(work)
    img = os.path.join(work, "disk.img")
    subprocess.run(["cp", "--sparse=always", disk, img], check=True)
    return img


def add_app(img, *args):
    subprocess.run(["bash", os.path.join(HERE, "add_app.sh"), *args], check=True,
                   env=dict(os.environ, MYOS_DISK=img), stdout=subprocess.DEVNULL)


def test_apps(work, disk):
    img = disk_copy(disk, work)
    linux = os.path.join(work, "apptest")
    hello = os.path.join(work, "hello.elf")
    subprocess.run(["musl-gcc", "-static", "-O2", os.path.join(HERE, "apptest.c"), "-o", linux], check=True)
    subprocess.run([os.path.join(HERE, "myos-gcc"), "-O2", os.path.join(HERE, "../examples/hello-app/hello.c"), "-o", hello], check=True)
    add_app(img, linux, "--name", "App Test")
    add_app(img, hello, "--name", "Hello", "--window", "--glyph", "H")
    d = DesktopVM(work, img)
    try:
        d.until("desktop", lambda: "desktop" in d.windows())
        w, h, px = d.shot("1-home")
        check(len(set(px[i:i + 3] for i in range(0, len(px), 3 * 97))) > 40, "the home screen is blank")

        # Several apps at once: each must keep its own identity
        for app in ("sysmon", "files", "settings"):
            d.run("appctl open " + app)
            d.until(app, lambda: app in d.windows())
        wins = d.windows()
        check(len({v[0] for v in wins.values()}) == len(wins), f"window ids are not unique: {wins}")
        check(wins["settings"][7], "the newest window has no focus")
        d.run(f"wmctl focus {wins['files'][0]}")
        check(d.window("files")[7], "focus went to another window")
        d.run(f"wmctl move {wins['sysmon'][0]} 60 90")
        after = d.windows()
        check(after["sysmon"][2:4] == (60, 90) and after["settings"][2:4] == wins["settings"][2:4], "move hit the wrong window")
        d.shot("2-windows")

        # Files: open a folder and preview a file
        d.act("files", "demo.lua")
        d.settle(0.5)
        check("Ask about this file" in d.tree("files"), "no preview: " + d.tree("files"))
        d.shot("2b-files")

        # A panel stays visible above a maximized window
        d.run(f"wmctl maximize {wins['files'][0]}")
        _, _, fx, fy, fw, fh, state, _ = d.window("files")
        check(state == "maximized" and fy >= 36 and fy + fh <= h - 68, "a maximized window covers the panels")
        d.run(f"wmctl close {wins['files'][0]}")
        d.until("files closed", lambda: "files" not in d.windows())
        d.run(f"wmctl close {wins['settings'][0]}")

        # End a process from System Monitor
        d.vm.send_line("sleep 500 &")
        d.vm.wait_for("[1]", timeout=10)
        d.act("sysmon", "Filter", "set_text", "sleep")
        row = d.until("sleep listed", lambda: re.search(r'"(sleep \(\d+\))"', d.tree("sysmon")))
        d.act("sysmon", row.group(1))
        d.act("sysmon", "Force end")
        d.until("sleep ended", lambda: "sleep" not in d.run("ps"))
        d.shot("3-sysmon")
        d.run(f"wmctl close {wins['sysmon'][0]}")

        # A Linux program in its sandbox, opened with a real mouse click in the launcher
        d.click(48, 18)
        d.until("launcher", lambda: "Apps" in [v[1] for v in d.windows().values()])
        d.type("app test")
        d.settle(0.6)
        d.shot("4-launcher")
        d.key("ret")
        d.until("terminal", lambda: "term" in d.windows())
        text = d.until("program output", lambda: (lambda t: t if "APPTEST done" in t else None)(d.tree("term")))
        d.shot("5-sandbox")
        check("own folder: ALLOWED" in text, "the app cannot use its own folder:\n" + text)
        check(text.count("ALLOWED") == 1, "the sandbox leaks:\n" + text)
        d.key("ret")
        d.until("terminal closed on a key", lambda: "term" not in d.windows())

        # A window app added from the host
        d.run("appctl open hello")
        d.until("hello", lambda: any(v[1] == "Hello" for v in d.windows().values()))
        app = next(a for a, v in d.windows().items() if v[1] == "Hello")
        _, _, wx, wy, *_ = d.window(app)
        d.click(wx + 120, wy + 86)
        d.settle(0.5)
        # The window manager is busy while someone types: Shift still belongs to the right letter
        wm = re.search(r"^\s*(\d+)\s.*\bwm(\.elf)?\s*$", d.run("ps"), re.M).group(1)
        d.run(f"kill -STOP {wm}")
        d.type("PraXis")
        d.settle(0.5)
        d.run(f"kill -CONT {wm}")
        d.click(wx + 88, wy + 143)
        d.click(wx + 88, wy + 143)
        d.until("typed text", lambda: '"PraXis"' in d.tree(app))
        d.shot("6-hello")
        check("(sandboxed)" not in d.window(app)[1] and "AGENT 0" not in
              next(l for l in d.run("wmctl list").splitlines() if '"Hello"' in l), "the added app runs without a sandbox")
        d.run(f"wmctl close {d.window(app)[0]}")
        d.until("hello closed", lambda: app not in d.windows())

        # Install, trust and remove inside MyOS
        out = d.run("appctl install /bin/cal.elf --name Calendar")
        check("runs in a sandbox" in out, out)
        check("sandboxed" in next(l for l in d.run("appctl list").splitlines() if l.startswith("calendar")), "not sandboxed")
        d.run("appctl trust calendar")
        check("trusted" in next(l for l in d.run("appctl list").splitlines() if l.startswith("calendar")), "trust did not work")
        check("already exists" in d.run("appctl install /bin/cal.elf --name Files"), "a system app was shadowed")
        check("must be a folder inside /home" in d.run("appctl install /bin/cal.elf --name X --folder /etc"), "folder /etc accepted")
        d.run("appctl remove calendar")
        check("calendar" not in d.run("appctl list") and "calendar" not in d.run("cat /etc/myos/trusted-apps"), "remove left traces")

        # App Center shows apps and packages
        d.run("appctl open appcenter")
        d.until("app center", lambda: "appcenter" in d.windows())
        d.settle(1)
        d.shot("7-appcenter")
        d.act("appcenter", "Add an app")
        d.settle(0.5)
        d.shot("8-add")
        d.act("appcenter", "Packages")
        d.settle(2)
        d.shot("9-packages")
        tree = d.tree("appcenter")
        if '"Install"' in tree: # hello-mpkg is the second row
            _, _, ax, ay, *_ = d.window("appcenter")
            d.click(ax + 632, ay + 134)
            d.until("package installed", lambda: "hello-mpkg" in d.run("mpkg list"), timeout=40)
        d.run(f"wmctl minimize {d.window('appcenter')[0]}")

        # Terminals: Ctrl+C reaches the program, and Linux programs run
        d.run("appctl open terminal")
        d.until("shell", lambda: "term" in d.windows() and "sh:/home$" in d.tree("term"))
        d.type("sleep 100\n")
        d.settle(1)
        d.key("ctrl-c")
        d.settle(0.5)
        d.type("echo stopped\n")
        d.until("Ctrl+C", lambda: d.tree("term").count("stopped") >= 2, timeout=10)
        d.run(f"wmctl close {d.window('term')[0]}")
        d.until("terminal closed", lambda: "term" not in d.windows())
        have = d.run("appctl list")
        for app, line, want in (("linux", "seq 1 6 | sed s/6/six/ | tail -n 1\n", "\nsix\n"),
                                ("python", "import sys, json; print(sys.version[:4], json.dumps([1]))\n", "\n3.12 [1]\n")):
            if not any(l.startswith(app + " ") for l in have.splitlines()):
                continue # not part of this build
            d.run("appctl open " + app)
            d.until(app, lambda: "term" in d.windows() and any(c in d.tree("term") for c in ("/home #", "/home $", ">>>")))
            d.settle(0.5)
            d.type(line)
            d.until(app + " output", lambda: want in d.tree("term"))
            if app == "linux":
                d.type("clear; vi /home/demo.lua\n") # a full-screen program
                d.until("vi", lambda: "Fibonacci" in d.tree("term"))
            d.shot("9-" + app)
            d.run(f"wmctl close {d.window('term')[0]}")
            d.until("terminal closed", lambda: "term" not in d.windows())

        # The shell comes back if it stops
        pid = next(l.split()[0] for l in d.run("ps").splitlines() if "desktop.elf" in l and "startdesktop" not in l)
        d.run("kill -9 " + pid)
        d.until("shell restart", lambda: "desktop" in d.windows() and
                any("desktop.elf" in l and "start" not in l and l.split()[0] != pid for l in d.run("ps").splitlines()))
        check("appcenter" in d.windows(), "apps were lost when the shell restarted")
        check("PAGE FAULT" not in d.vm.accum, "a program crashed")
        d.vm.poweroff()
    finally:
        d.close()


def test_assistant(work, disk):
    img = disk_copy(disk, work)
    api = FakeClaude()
    srv = api.serve()
    import socket
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    env = dict(os.environ, ANTHROPIC_API_KEY="test-key", ANTHROPIC_BASE_URL=f"http://127.0.0.1:{srv.server_port}")
    env.pop("ANTHROPIC_MODEL", None)
    env.pop("ANTHROPIC_EFFORT", None)
    with open(os.path.join(work, "bridge.log"), "w") as log:
        bridge = subprocess.Popen([sys.executable, os.path.join(HERE, "hostbridge.py"), "--port", str(port),
                                   "--backend", "anthropic"], stdout=log, stderr=subprocess.STDOUT, env=env)
    d = None
    try:
        check(wait_tcp_port("127.0.0.1", port), "bridge did not start")
        d = DesktopVM(work, img, serial2=f"tcp:127.0.0.1:{port}")
        d.until("desktop", lambda: "desktop" in d.windows())
        d.settle(3)
        d.shot("0-home")

        # Ask from the home screen with the real keyboard
        d.click(420, 156)
        d.type("save a note")
        d.key("ret")
        d.until("assistant window", lambda: "assistant" in d.windows())
        d.until("note saved", lambda: "line two" in d.run("cat /home/out/note.txt"))
        d.settle(3)
        d.shot("a-answer")

        # Take the note back with the button, also during an emergency stop, in which no agent can start
        d.key("ctrl-alt-esc")
        d.until("emergency stop", lambda: "SUSPENDED" in d.run("agentctl list"))
        late = re.search(r"Agent (\d+) created", d.run("agentctl create late --exec /bin")).group(1)
        # Quoted, so that the echoed command line never matches, also when a kernel message splits it
        out = d.run(f"agentctl run {late} echo RAN'-'ANYWAY")
        check("is suspended" in out and "RAN-ANYWAY" not in out, "an agent started during the emergency stop: " + out)
        d.act("assistant", "Undo changes")
        d.until("undone", lambda: "line two" not in d.run("cat /home/out/note.txt"))
        d.key("ctrl-alt-esc")
        d.until("stop lifted", lambda: "SUSPENDED" not in d.run("agentctl list"))
        d.run(f"agentctl kill {late}")
        d.settle(0.5)
        d.shot("a2-undone")
        check('"Undo changes"' not in d.tree("assistant"), "the undo button is still there")
        d.act("assistant", "Message", "set_text", "save a note")
        d.act("assistant", "Send")
        d.until("note saved again", lambda: "line two" in d.run("cat /home/out/note.txt"))
        d.settle(3)

        # A delete needs the trusted dialog: first refuse, then allow with the mouse
        d.act("assistant", "Message", "set_text", "delete it")
        d.act("assistant", "Send")
        d.until("approval", lambda: "fs.delete" in d.run("intentctl approvals"))
        d.dialog()
        d.shot("b-approval")
        d.key("esc")
        d.until("refused", lambda: "fs.delete" not in d.run("intentctl approvals"))
        check("line two" in d.run("cat /home/out/note.txt"), "a refused delete went through")
        d.settle(3)
        d.act("assistant", "Message", "set_text", "delete it now")
        d.act("assistant", "Send")
        d.until("second approval", lambda: "fs.delete" in d.run("intentctl approvals"))
        d.click(*d.dialog())
        d.until("deleted", lambda: "line two" not in d.run("cat /home/out/note.txt"))
        d.settle(3)

        # The assistant can open apps for the user
        d.act("assistant", "Message", "set_text", "open the terminal please")
        d.act("assistant", "Send")
        d.until("terminal", lambda: "term" in d.windows())
        d.settle(1.5)
        d.shot("c-open")

        # The Agents app shows the running agent and its limits
        d.run("appctl open agents")
        d.until("agents app", lambda: "agents" in d.windows() and "assistant (" in d.tree("agents"))
        d.shot("c2-agents")
        d.act("agents", "Pause")
        d.until("paused", lambda: '"Resume"' in d.tree("agents"))
        d.act("agents", "Resume")
        d.until("resumed", lambda: '"Pause"' in d.tree("agents"))

        # A standing agent: the app only asks, and the trusted dialog approves
        d.run("mkdir /home/agents; echo 'goal=do nothing' > /home/agents/idle.agent; echo 'every=1h' >> /home/agents/idle.agent; "
              "echo 'read=/home/data' >> /home/agents/idle.agent")
        d.act("agents", "Standing")
        d.until("standing agent listed", lambda: '"idle"' in d.tree("agents") and '"Approve"' in d.tree("agents"))
        d.shot("c3-standing")
        d.act("agents", "Approve")
        d.until("approval", lambda: "standing.approve" in d.run("intentctl approvals"))
        allow = d.dialog()
        d.shot("c4-standing-approval")
        check("needs approval" in d.run("agentd list"), "approved before the user agreed")
        d.click(*allow)
        d.until("approved", lambda: "waiting" in d.run("agentd list") and '"Withdraw"' in d.tree("agents"))
        d.shot("c5-approved")

        # Two requests at once: a click answers the one on screen, never one that arrived later
        d.run("echo one > /home/out/d1.txt; echo two > /home/out/d2.txt")
        for n in (1, 2):
            d.run(f"intentctl call fs.delete '{{\"path\":\"/home/out/d{n}.txt\"}}' &")
            d.settle(1)
        d.until("both wait", lambda: d.run("intentctl approvals").count("fs.delete") >= 2)
        d.shot("c6-two-approvals")
        d.click(*d.dialog())
        d.until("the first is deleted", lambda: "d1.txt" not in d.run("ls /home/out"))
        check("d2.txt" in d.run("ls /home/out"), "one click approved two requests")
        d.settle(0.8)
        d.shot("c7-second-approval")
        d.key("esc")
        d.until("the second is refused", lambda: "fs.delete" not in d.run("intentctl approvals"))
        check("d2.txt" in d.run("ls /home/out"), "a refused delete went through")

        # Closing the window ends its agent
        d.run(f"wmctl close {d.window('assistant')[0]}")
        d.until("agent ended", lambda: "agentrun" not in d.run("ps"))
        check(not api.problems, f"the API rejected requests: {api.problems}")
        check("PAGE FAULT" not in d.vm.accum, "a program crashed")
        d.shot("d-activity")
        d.vm.poweroff()
    finally:
        if d:
            d.close()
        bridge.kill()
        srv.shutdown()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--disk", default=os.path.join(HERE, "..", "disk.img"))
    ap.add_argument("--shots", help="copy screenshots here")
    ap.add_argument("--keep", help="copy screenshots and logs here if a test fails")
    ap.add_argument("--only", choices=["apps", "assistant"])
    args = ap.parse_args()
    root = tempfile.mkdtemp(prefix="myos_desk_", dir=os.environ.get("MYOS_TMPDIR", "/var/tmp"))
    failed = []

    def run(fn):
        t0 = time.monotonic()
        try:
            fn(os.path.join(root, fn.__name__), args.disk)
            print(f"PASSED: {fn.__name__} ({time.monotonic() - t0:.0f}s)", flush=True)
        except Exception as e:
            failed.append(fn.__name__)
            print(f"FAILED: {fn.__name__}: {type(e).__name__}: {e}", flush=True)

    threads = [threading.Thread(target=run, args=(f,)) for f in (test_apps, test_assistant)
               if not args.only or f.__name__ == "test_" + args.only]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    shots = args.shots or (args.keep if failed else None)
    if shots:
        os.makedirs(shots, exist_ok=True)
        for d, _, files in os.walk(root):
            for f in files:
                if f.endswith((".png", ".log")):
                    prefix = os.path.basename(d) + "-" if f.endswith(".log") else ""
                    shutil.copy(os.path.join(d, f), os.path.join(shots, prefix + f))
    shutil.rmtree(root, ignore_errors=True)
    if failed:
        sys.exit(1)
    print("ALL DESKTOP TESTS PASSED")


if __name__ == "__main__":
    main()
