#!/usr/bin/env python3
"""Network cards: DHCP, ping, transfers in both directions, the killswitch, two cards, and no card."""

import hashlib
import http.server
import os
import re
import socket
import struct
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402

DATA = os.urandom(2 * 1024 * 1024 + 4321)
TEXT = os.urandom(150000).hex().encode() # BusyBox wget ends an upload at the first zero byte
CARDS = ["virtio-net-pci", "e1000", "e1000-82545em", "e1000e", "rtl8139", "pcnet"]


class Handler(http.server.BaseHTTPRequestHandler):
    uploads = {}

    def do_GET(self):
        body = TEXT if self.path == "/text" else DATA
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        Handler.uploads[self.path] = body
        self.send_response(200)
        self.send_header("Content-Length", "3")
        self.end_headers()
        self.wfile.write(b"ok\n")

    def log_message(self, *args):
        pass


def need(cond, text):
    if not cond:
        raise AssertionError(text)


def frames(path):
    """The Ethernet frames of a pcap file; the last one may still be incomplete"""
    raw, at, out = open(path, "rb").read(), 24, []
    while at + 16 <= len(raw):
        n = struct.unpack_from("<I", raw, at + 8)[0]
        out.append(raw[at + 16:at + 16 + n])
        at += 16 + n
    return out


def dhcp_types(all_frames):
    """Message types of the DHCP packets"""
    types = []
    for f in all_frames:
        if f[12:14] == b"\x08\x00" and f[23] == 17 and f[34:36] in (b"\0\x43", b"\0\x44"):
            m = re.search(rb"\x63\x82\x53\x63\x35\x01(.)", f, re.S)
            if m:
                types.append(m.group(1)[0])
    return types


def counters(vm, dev):
    out = vm.run("cat /proc/net/dev")
    m = re.search(dev + r":((?:\s+\d+){16})", out)
    need(m, f"no {dev} in /proc/net/dev:\n{out}")
    v = [int(x) for x in m.group(1).split()]
    return {"rx": v[1], "rx_err": v[2], "rx_drop": v[3], "tx": v[9], "tx_err": v[10], "tx_drop": v[11]}


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def healthy(vm):
    need(not re.search(r"PANIC|PAGE FAULT|\*\*\*", vm.console), vm.console[-3000:])


def test_card(card, port, tmp):
    pcap = os.path.join(tmp, card + ".pcap")
    mac = "52:54:00:ab:cd:%02x" % (CARDS.index(card) + 1)
    raw_mac = bytes.fromhex(mac.replace(":", ""))
    udp = free_udp_port()
    # The client falls back to 10.0.2.15 without an answer, so the server gives out something else
    extra = ["-netdev", f"user,id=n0,dhcpstart=10.0.2.40,hostfwd=udp:127.0.0.1:{udp}-10.0.2.15:9",
             "-device", f"{card},netdev=n0,mac={mac}", "-object", f"filter-dump,id=f0,netdev=n0,file={pcap}"]
    with KernelVM(extra=extra) as vm:
        need("eth0 is the default network device" in vm.console, card + ": not the default device")
        if card != "virtio-net-pci":
            need("eth0: " in vm.console and mac in vm.console.lower(), card + ": no MAC address in the boot log")
        vm.check("dhcp", "Lease acquired: IP=10.0.2.40")
        need(dhcp_types(frames(pcap))[:4] == [1, 2, 3, 5], f"{card}: DHCP was {dhcp_types(frames(pcap))}")
        vm.check("ping -c 2 10.0.2.2", "2 packets transmitted, 2 received")
        vm.check("ping -c 1 10.0.2.77", "1 packets transmitted, 0 received") # ping must be able to fail

        url = f"http://10.0.2.2:{port}/{card}"
        vm.run(f"/usr/bin/wget -q -O /tmp/data {url}", timeout=40)
        vm.check("/usr/bin/sha256sum /tmp/data", hashlib.sha256(DATA).hexdigest())
        vm.run(f"/usr/bin/wget -q -O /tmp/text http://10.0.2.2:{port}/text")
        vm.run(f"/usr/bin/wget -q -O /tmp/answer --post-file=/tmp/text {url}", timeout=40)
        need(Handler.uploads.get("/" + card) == TEXT,
             f"{card}: upload arrived as {len(Handler.uploads.get('/' + card, b''))} bytes")
        before = counters(vm, "eth0")
        need(before["rx"] > len(DATA) / 1460 and before["tx"] > len(TEXT) / 1460 and not before["rx_err"], f"{card}: {before}")

        # The killswitch: nothing leaves, and what arrives is dropped
        vm.run("echo 1 > /proc/sys/net/killswitch")
        sent = sum(f[6:12] == raw_mac for f in frames(pcap))
        vm.check("ping -c 1 10.0.2.2", "0 received")
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            for _ in range(5):
                s.sendto(b"x" * 100, ("127.0.0.1", udp))
        time.sleep(0.3)
        vm.run(f"/usr/bin/wget -q -O /tmp/none {url}", timeout=60)
        vm.check("ls /tmp", "data")
        blocked = counters(vm, "eth0")
        seen = frames(pcap)
        need(sum(f[6:12] == raw_mac for f in seen) == sent, card + ": frames left in spite of the killswitch")
        need(blocked["tx"] == before["tx"] and blocked["rx"] == before["rx"], f"{card}: {before} {blocked}")
        need(blocked["rx_drop"] > before["rx_drop"], f"{card}: arriving frames were not counted as dropped: {blocked}")
        vm.run("echo 0 > /proc/sys/net/killswitch")
        vm.check("ping -c 1 10.0.2.2", "1 received")

        foreign = {f[6:12].hex() for f in seen if f[6:12] != raw_mac and not f[6:10] == b"\x52\x55\x0a\0"}
        need(not foreign, f"{card}: frames with the source addresses {foreign}")
        healthy(vm)
        vm.poweroff()


def monitor(path, command):
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(path)
        s.settimeout(2)
        s.recv(4096)
        s.sendall(command.encode() + b"\n")
        time.sleep(0.2)


def test_two_cards(tmp):
    """Names, one address, and the second card takes over when the first loses its cable"""
    sock = os.path.join(tmp, "mon")
    extra = ["-monitor", f"unix:{sock},server,nowait"]
    for i, card in enumerate(["e1000", "rtl8139"]):
        extra += ["-netdev", f"user,id=n{i}", "-device", f"{card},id=c{i},netdev=n{i}"]
    with KernelVM(extra=extra) as vm:
        need(re.search(r"\[e1000\] eth0:", vm.console) and re.search(r"\[rtl8139\] eth1:", vm.console), "names")
        vm.check("cat /proc/net/route", "eth0", absent=("eth1",))
        vm.check("ping -c 1 10.0.2.2", "1 received")
        need(counters(vm, "eth0")["tx"] and not counters(vm, "eth1")["tx"], "eth0 must be used")
        monitor(sock, "set_link c0 off")
        vm.run("true")
        need("eth0: link down" in vm.console and "eth1 is the default" in vm.console, "no message about the link")
        vm.check("cat /proc/net/route", "eth1", absent=("eth0",))
        vm.check("ping -c 1 10.0.2.2", "1 received")
        need(counters(vm, "eth1")["tx"], "eth1 must be used")
        monitor(sock, "set_link c0 on") # coming back does not interrupt what works
        vm.run("true")
        vm.check("cat /proc/net/route", "eth1", absent=("eth0",))
        vm.check("ping -c 1 10.0.2.2", "1 received")
        healthy(vm)
        vm.poweroff()


def test_no_card(tmp):
    with KernelVM(extra=["-nic", "none"]) as vm: # without this QEMU adds an e1000
        need(not re.search(r"\[(e1000|rtl8139|pcnet)\]", vm.console), "a driver found a card that is not there")
        vm.check("cat /proc/net/dev", "lo:", absent=("eth0",))
        vm.check("ping -c 1 127.0.0.1", "1 received")
        vm.check("ping -c 1 10.0.2.2", "0 received")
        healthy(vm)
        vm.poweroff()


def main():
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    port = server.server_address[1]
    only = sys.argv[1:]
    with tempfile.TemporaryDirectory(dir="/var/tmp") as tmp, ThreadPoolExecutor(2) as pool:
        jobs = {c: pool.submit(test_card, c, port, tmp) for c in CARDS if not only or c in only}
        if not only:
            jobs["two cards"] = pool.submit(test_two_cards, tmp)
            jobs["no card"] = pool.submit(test_no_card, tmp)
        failed = 0
        for name, job in jobs.items():
            try:
                job.result()
                print("ok:", name, flush=True)
            except Exception as e:
                failed += 1
                print(f"FAILED: {name}: {e}", flush=True)
    server.shutdown()
    if failed:
        sys.exit(1)
    print("ALL NETWORK CARD TESTS PASSED")


if __name__ == "__main__":
    main()
