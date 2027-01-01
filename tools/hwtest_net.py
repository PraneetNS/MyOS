#!/usr/bin/env python3
"""Network cards: DHCP, ping, transfers in both directions, the killswitch, two cards, and no card."""

import hashlib
import http.server
import os
import re
import socket
import struct
import subprocess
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
    extra = ["-netdev", f"user,id=n0,dhcpstart=10.0.2.40,hostfwd=udp:127.0.0.1:{udp}-10.0.2.40:9",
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


def route_cards(vm):
    """The devices in the routing table, without kernel messages that arrive in between"""
    return set(re.findall(r"^[0-9.]+ +[0-9.]+ +0x\d+ .* (\w+) *$", vm.run("cat /proc/net/route"), re.M))


def test_two_cards(tmp):
    """Names, one address, and the second card takes over when the first loses its cable"""
    sock = os.path.join(tmp, "mon")
    extra = ["-monitor", f"unix:{sock},server,nowait"]
    for i, card in enumerate(["e1000", "rtl8139"]):
        extra += ["-netdev", f"user,id=n{i}", "-device", f"{card},id=c{i},netdev=n{i}"]
    with KernelVM(extra=extra) as vm:
        need(re.search(r"\[e1000\] eth0:", vm.console) and re.search(r"\[rtl8139\] eth1:", vm.console), "names")
        need(route_cards(vm) == {"lo", "eth0"}, "eth0 must have the address")
        vm.check("ping -c 1 10.0.2.2", "1 received")
        need(counters(vm, "eth0")["tx"] and not counters(vm, "eth1")["tx"], "eth0 must be used")
        monitor(sock, "set_link c0 off")
        vm.run("true")
        need("eth0: link down" in vm.console and "eth1 is the default" in vm.console, "no message about the link")
        need(route_cards(vm) == {"lo", "eth1"}, "eth1 must have the address")
        vm.check("ping -c 1 10.0.2.2", "1 received")
        need(counters(vm, "eth1")["tx"], "eth1 must be used")
        monitor(sock, "set_link c0 on") # coming back does not interrupt what works
        vm.run("true")
        need(route_cards(vm) == {"lo", "eth1"}, "eth1 must have the address")
        vm.check("ping -c 1 10.0.2.2", "1 received")
        healthy(vm)
        vm.poweroff()


def test_other_network(tmp):
    """Nothing here is what QEMU uses by default, so only a lease that is really applied can work"""
    user = "user,id=n0,net=192.168.77.0/24,host=192.168.77.1,dns=192.168.77.3,dhcpstart=192.168.77.50"
    pcap = os.path.join(tmp, "other.pcap")
    address = os.path.join(tmp, "address")
    with open(address, "w") as f:
        f.write("192.168.77.62 255.255.255.0 192.168.77.1 192.168.77.3\n")
    tinybox = os.path.join(HERE, "..", "build", "tiny", "tinybox.elf") # it can run commands as an agent
    subprocess.run(["make", "-C", os.path.join(HERE, ".."), "TINY=1", "build/tiny/tinybox.elf"], check=True, stdout=subprocess.DEVNULL)
    with KernelVM({"/home/address": address, "/bin/tinybox": tinybox}, extra=["-netdev", user, "-device", "e1000,netdev=n0,mac=52:54:00:77:00:01",
                         "-object", f"filter-dump,id=f0,netdev=n0,file={pcap}"]) as vm:
        vm.check("ping -c 1 192.168.77.1", "0 received")
        vm.check("dhcp", "IP=192.168.77.50 Mask=255.255.255.0 GW=192.168.77.1 DNS=192.168.77.3")
        ask = next(f for f in frames(pcap) if f[12:14] == b"\x08\x00" and f[23] == 17 and f[36:38] == b"\0\x43")
        need(ask[:6] == b"\xff" * 6 and ask[26:34] == b"\0" * 4 + b"\xff" * 4, "DISCOVER must go from 0.0.0.0 to everybody")
        need(ask[70:76].hex() == "525400770001", "wrong MAC address in DISCOVER")
        vm.check("ifconfig", "52:54:00:77:00:01", "192.168.77.50")
        vm.check("cat /etc/resolv.conf", "nameserver 192.168.77.3")
        vm.check("ping -c 1 192.168.77.1", "1 received")

        vm.check("netctl static 192.168.77.60 255.255.255.0 192.168.77.1; echo rc=$?", "rc=0")
        vm.check("ping -c 1 192.168.77.1", "1 received")
        vm.check("ifconfig eth0 192.168.77.61; echo rc=$?", "rc=0")
        vm.check("cat /proc/sys/net/address", " 192.168.77.61 255.255.255.0 192.168.77.1 192.168.77.3")
        vm.check("netctl up", "Address 192.168.77.60")
        vm.check("cat /proc/sys/net/address", " 192.168.77.60 255.255.255.0 192.168.77.1 192.168.77.3")
        for bad in ("127.0.0.1 255.0.0.0", "192.168.77.9 255.0.255.0", "192.168.77.255 255.255.255.0",
                    "300.1.1.1 255.0.0.0", "1.2.3 255.0.0.0", "224.0.0.1 255.0.0.0"):
            vm.check(f"netctl static {bad} 192.168.77.1; echo rc=$?", "rc=1")
        vm.check("cat /proc/sys/net/address", " 192.168.77.60 255.255.255.0 192.168.77.1 192.168.77.3")
        # An agent with every right to files still cannot move the machine to another network
        vm.check("/bin/tinybox confine -r / -w / cp /home/address /proc/sys/net/address; echo rc=$?", absent=("rc=0",))
        vm.check("cat /proc/sys/net/address", " 192.168.77.60 ")
        vm.check("tail -n 5 /proc/agents/log", "write /proc/sys/net/address denied for agent")
        vm.check("/bin/tinybox cp /home/address /proc/sys/net/address; cat /proc/sys/net/address", " 192.168.77.62 ")
        healthy(vm)
        vm.poweroff()


def test_wire(tmp):
    """Raw frames: no DHCP server at all, and packets for 127.0.0.1 from outside"""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        guest = free_udp_port()
        net = (f"dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port={guest},"
               f"remote.type=inet,remote.host=127.0.0.1,remote.port={s.getsockname()[1]}")
        with KernelVM(extra=["-netdev", net, "-device", "e1000,netdev=n0,mac=52:54:00:77:00:02"]) as vm:
            out = vm.check("dhcp; echo rc=$?", "no DHCP server answered", "rc=1", absent=("Lease acquired",), timeout=40)
            need("10.0.2.15" in out, out)
            mac, peer = bytes.fromhex("525400770002"), bytes.fromhex("525400770099")
            here, there = bytes([10, 0, 2, 15]), bytes([10, 0, 2, 9])

            def checksum(b):
                n = sum(struct.unpack(f">{len(b) // 2}H", b))
                n = (n & 0xFFFF) + (n >> 16)
                return struct.pack(">H", ~((n & 0xFFFF) + (n >> 16)) & 0xFFFF)

            def echo(dst):
                icmp = b"\x08\0\0\0" + b"\x12\x34\0\x01" + b"abcdefgh"
                icmp = icmp[:2] + checksum(icmp) + icmp[4:]
                ip = struct.pack(">BBHHHBBH", 0x45, 0, 20 + len(icmp), 1, 0, 64, 1, 0) + there + dst
                return mac + peer + b"\x08\0" + ip[:10] + checksum(ip) + ip[12:] + icmp

            def replies(dst):
                s.settimeout(0.5)
                n = 0
                try:
                    s.sendto(echo(dst), ("127.0.0.1", guest))
                    while True:
                        f = s.recv(4096)
                        n += f[12:14] == b"\x08\0" and f[23] == 1 and f[34] == 0
                except socket.timeout:
                    return n

            arp = struct.pack(">HHBBH", 1, 0x800, 6, 4, 2) + peer + there + mac + here
            s.sendto(mac + peer + b"\x08\x06" + arp, ("127.0.0.1", guest)) # the guest must know where to answer
            need(replies(here) == 1, "no answer to a normal ping")
            need(replies(bytes([127, 0, 0, 1])) == 0, "answered a packet for 127.0.0.1 from the network")
            need(replies(here) == 1, "no answer to a normal ping afterwards")
            healthy(vm)
            vm.poweroff()


def test_no_card(tmp):
    with KernelVM(extra=["-nic", "none"]) as vm: # without this QEMU adds an e1000
        need(not re.search(r"\[(e1000|rtl8139|pcnet)\]", vm.console), "a driver found a card that is not there")
        vm.check("cat /proc/net/dev", "lo:", absent=("eth0",))
        vm.check("ping -c 1 127.0.0.1", "1 received")
        vm.check("dhcp; echo rc=$?", "no network card", "rc=1")
        vm.check("ping -c 1 10.0.2.2", "0 received")
        healthy(vm)
        vm.poweroff()


def test_loopback(tmp):
    with KernelVM() as vm:
        vm.check("nettest loopback; echo rc=$?", "every byte right", "closes at once", "rc=0", timeout=60)
        healthy(vm)
        vm.poweroff()


def test_uploads(port):
    """For a kernel built with MYOS_NET_FAULTS, where every 40th packet cannot be sent: no byte may change"""
    with KernelVM(extra=["-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"]) as vm:
        vm.run("dhcp")
        for n in range(4):
            vm.run(f"/usr/bin/wget -q -O /tmp/text http://10.0.2.2:{port}/text", timeout=40)
            vm.run(f"/usr/bin/wget -q -O /tmp/answer --post-file=/tmp/text http://10.0.2.2:{port}/up{n}", timeout=20)
            need(Handler.uploads.get(f"/up{n}") == TEXT, f"upload {n} is not what was sent")
        healthy(vm)


def main():
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    port = server.server_address[1]
    only = sys.argv[1:]
    if only == ["--uploads"]:
        try:
            test_uploads(port)
        except AssertionError as e:
            print(f"UPLOADS FAILED: {str(e)[-1500:]}")
            sys.exit(1)
        print("UPLOADS PASSED")
        return
    with tempfile.TemporaryDirectory(dir="/var/tmp") as tmp, ThreadPoolExecutor(2) as pool:
        jobs = {c: pool.submit(test_card, c, port, tmp) for c in CARDS if not only or c in only}
        for name, test in (("two cards", test_two_cards), ("other network", test_other_network), ("wire", test_wire),
                           ("no card", test_no_card), ("loopback", test_loopback)):
            if not only or name in only:
                jobs[name] = pool.submit(test, tmp)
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
