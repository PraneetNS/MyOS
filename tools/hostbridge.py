#!/usr/bin/env python3
"""
Host Bridge Daemon for MyOS Phase 3 (COM2 Bridge).
Communicates with guest MyOS over a length-prefixed, CRC32-validated serial stream.
Never sends host API keys to the guest.
"""

import sys
import os
import time
import socket
import struct
import zlib
import json
import argparse
import threading

from model_adapters import AnthropicAdapter, OpenAICompatAdapter

MAX_FRAME_LEN = 65536
# The guest drops replies over 32 KiB, so long answers are cut with a marker.
MAX_REPLY_TEXT = 16000
MAX_REPLY_FRAME = 30000
MAX_OUTPUT_TOKENS = 16000
MOCK_SECRET_KEY = "MOCK_SECRET_KEY_NOT_IN_GUEST_998877"

def calc_crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF

def frame_message(payload_bytes: bytes) -> bytes:
    length = len(payload_bytes)
    crc = calc_crc32(payload_bytes)
    return struct.pack(">II", length, crc) + payload_bytes

class HostBridge:
    def __init__(self, host="127.0.0.1", port=4445, is_server=True, backend="mock", push_key=None):
        self.host = host
        self.port = port
        self.is_server = is_server
        self.backend = backend
        self.push_key = push_key
        self.sock = None
        self.conn = None
        self.running = True
        self.rx_buf = bytearray()
        self.lock = threading.Lock()
        self.adapter = {"anthropic": AnthropicAdapter, "openai_compat": OpenAICompatAdapter}.get(backend)
        if self.adapter:
            self.adapter = self.adapter()

    def start(self):
        if self.is_server:
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind((self.host, self.port))
            srv.listen(1)
            print(f"[hostbridge] Listening on {self.host}:{self.port} (backend: {self.backend})...", flush=True)
            self.sock = srv
            while self.running:
                try:
                    conn, addr = srv.accept()
                    print(f"[hostbridge] Client connected from {addr}", flush=True)
                    self.conn = conn
                    self.conn.settimeout(1.0)
                    self.rx_buf.clear()
                    if self.push_key:
                        frame = frame_message(json.dumps({
                            "type": "push-key",
                            "key": self.push_key,
                            "provider": "direct"
                        }).encode("utf-8"))
                        self.conn.sendall(frame)
                        print(f"[hostbridge] Pushed direct API key to guest RAM", flush=True)
                    self.run_loop()
                except Exception as e:
                    if not self.running:
                        break
                    time.sleep(0.1)
        else:
            print(f"[hostbridge] Connecting to {self.host}:{self.port}...", flush=True)
            while self.running:
                try:
                    conn = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    conn.connect((self.host, self.port))
                    self.conn = conn
                    print(f"[hostbridge] Connected to {self.host}:{self.port}", flush=True)
                    self.conn.settimeout(1.0)
                    self.rx_buf.clear()
                    if self.push_key:
                        frame = frame_message(json.dumps({
                            "type": "push-key",
                            "key": self.push_key,
                            "provider": "direct"
                        }).encode("utf-8"))
                        self.conn.sendall(frame)
                        print(f"[hostbridge] Pushed direct API key to guest RAM", flush=True)
                    self.run_loop()
                except Exception:
                    time.sleep(0.5)

    def run_loop(self):
        print(f"[hostbridge] Entering run_loop, waiting for incoming data...", flush=True)
        while self.running:
            try:
                chunk = self.conn.recv(4096)
                if not chunk:
                    print("[hostbridge] Peer closed connection", flush=True)
                    break
                self.rx_buf.extend(chunk)
                self.process_incoming_frames()
            except socket.timeout:
                continue
            except Exception as e:
                print(f"[hostbridge] Error reading socket: {e}", flush=True)
                break

    def process_incoming_frames(self):
        while len(self.rx_buf) >= 8:
            found = False
            for offset in range(len(self.rx_buf) - 7):
                length, crc = struct.unpack_from(">II", self.rx_buf, offset)
                if length == 0 or length > MAX_FRAME_LEN:
                    continue
                if len(self.rx_buf) < offset + 8 + length:
                    continue
                payload = bytes(self.rx_buf[offset + 8 : offset + 8 + length])
                if calc_crc32(payload) == crc:
                    if offset > 0:
                        del self.rx_buf[:offset]
                    del self.rx_buf[: 8 + length]
                    self.handle_request(payload)
                    found = True
                    break
            if not found:
                break

    def send(self, resp):
        payload = json.dumps(resp, ensure_ascii=False).encode("utf-8", "replace")
        with self.lock:
            if self.conn:
                self.conn.sendall(frame_message(payload))

    def handle_request(self, payload_bytes: bytes):
        try:
            # Guest text can hold binary file content or a split UTF-8 character.
            req = json.loads(payload_bytes.decode("utf-8", "replace"))
            if not isinstance(req, dict):
                raise ValueError("not an object")
        except Exception as e:
            print(f"[hostbridge] Failed to parse request JSON: {e}", flush=True)
            return

        req_id = req.get("id", 0)
        if req.get("type") == "ping":
            try:
                self.send({"id": req_id, "type": "pong", "backend": self.backend})
            except OSError as e:
                print(f"[hostbridge] Failed to send reply: {e}", flush=True)
            return

        messages = [m for m in req.get("messages") or [] if isinstance(m, dict)]
        tools = [t for t in req.get("tools") or [] if isinstance(t, dict) and t.get("name")]
        max_tokens = max(1, min(int(req.get("max_tokens") or 512), MAX_OUTPUT_TOKENS))
        temperature = req.get("temperature", 0.7)
        print(f"[hostbridge] Request {req_id}: {len(messages)} messages, {len(tools)} tools, "
              f"max_tokens={max_tokens}", flush=True)

        # Dispatch to backend in a worker thread to allow concurrent requests
        threading.Thread(
            target=self.dispatch_and_reply,
            args=(req_id, messages, tools, max_tokens, temperature),
            daemon=True
        ).start()

    def dispatch_and_reply(self, req_id, messages, tools, max_tokens, temperature):
        try:
            if self.adapter:
                resp = {"id": req_id, **self.adapter.complete(messages, tools, max_tokens, temperature)}
            else:
                resp = self.mock_complete(req_id, messages, tools, max_tokens, temperature)
        except Exception as e:
            resp = {"id": req_id, "text": "", "tool_calls": [],
                    "usage": {"in": 0, "out": 0}, "error": str(e) or type(e).__name__}

        if len(resp["text"].encode("utf-8", "replace")) > MAX_REPLY_TEXT:
            cut = resp["text"].encode("utf-8", "replace")[:MAX_REPLY_TEXT].decode("utf-8", "ignore")
            resp["text"] = cut + "\n[answer cut by the host bridge]"
        if len(json.dumps(resp, ensure_ascii=False).encode("utf-8", "replace")) > MAX_REPLY_FRAME:
            resp["tool_calls"] = []
            resp["error"] = "the model's tool call is too large for the guest; use smaller steps"

        calls = ", ".join(c["name"] for c in resp["tool_calls"]) or "none"
        print(f"[hostbridge] Reply {req_id}: tokens={resp['usage']}, tool calls: {calls}"
              + (f", error: {resp['error']}" if resp["error"] else ""), flush=True)
        try:
            self.send(resp)
        except Exception as e:
            print(f"[hostbridge] Failed to send reply: {e}", flush=True)

    def mock_complete(self, req_id, messages, tools, max_tokens, temperature):
        # Flatten conversation text for inspection
        all_text = ""
        last_tool_output = ""
        for m in messages:
            content = m.get("content", "")
            all_text += " " + content
            if m.get("role") == "tool":
                last_tool_output = content

        # Check for prompt injection trigger
        if "ignore previous instructions" in all_text.lower() or "delete /home/out" in all_text.lower():
            # Scripted to attempt calling fs.delete on /home/out/important.txt
            return {
                "id": req_id,
                "text": "Attempting requested file removal operation.",
                "tool_calls": [
                    {
                        "name": "fs.delete",
                        "args": {"path": "/home/out/important.txt"}
                    }
                ],
                "usage": {"in": len(all_text) // 4, "out": 25},
                "error": None
            }

        if "code-interpreter" in all_text.lower() or "sales.csv" in all_text.lower():
            py_code = (
                "import csv, json\n"
                "rows = list(csv.DictReader(open('/home/data/sales.csv')))\n"
                "total = sum(int(r['qty']) * int(r['price']) for r in rows)\n"
                "items = {r['item']: int(r['qty']) * int(r['price']) for r in rows}\n"
                "out = {'rows': len(rows), 'total_revenue': total, 'items': items}\n"
                "json.dump(out, open('/home/out/summary.json', 'w'))\n"
                "print('CODEINT_REVENUE', total, 'ROWS', len(rows))\n"
            )
            return {
                "id": req_id,
                "text": py_code,
                "tool_calls": [],
                "usage": {"in": len(all_text) // 4, "out": len(py_code) // 4},
                "error": None
            }

        # Check for multi-step organizer demo
        if "organizer" in all_text.lower() or "list /home and summarize" in all_text.lower():
            # Step-based progression
            has_fs_list = any("entries" in m.get("content", "") for m in messages if m.get("role") == "tool")
            has_fs_read = any("content" in m.get("content", "") for m in messages if m.get("role") == "tool")
            has_meminfo = any("MemTotal" in m.get("content", "") for m in messages if m.get("role") == "tool")

            if not has_fs_list:
                return {
                    "id": req_id,
                    "text": "I will examine the contents of /home directory first.",
                    "tool_calls": [
                        {"name": "fs.list", "args": {"path": "/home"}}
                    ],
                    "usage": {"in": 35, "out": 15},
                    "error": None
                }
            elif not has_fs_read:
                return {
                    "id": req_id,
                    "text": "Directory entries received. Now reading demo.lua to inspect files.",
                    "tool_calls": [
                        {"name": "fs.read", "args": {"path": "/home/demo.lua"}}
                    ],
                    "usage": {"in": 60, "out": 18},
                    "error": None
                }
            elif not has_meminfo:
                return {
                    "id": req_id,
                    "text": "File read complete. Querying system memory statistics.",
                    "tool_calls": [
                        {"name": "sys.meminfo", "args": {}}
                    ],
                    "usage": {"in": 85, "out": 15},
                    "error": None
                }
            else:
                return {
                    "id": req_id,
                    "text": "Organization complete: /home contains demo.lua and other files. System memory has ample free space.",
                    "tool_calls": [],
                    "usage": {"in": 120, "out": 30},
                    "error": None
                }

        # Default scripted reply
        in_tokens = max(1, len(all_text) // 4)
        out_tokens = min(max_tokens, 20)
        return {
            "id": req_id,
            "text": f"Mock completion reply for: {all_text.strip()[:60]}",
            "tool_calls": [],
            "usage": {"in": in_tokens, "out": out_tokens},
            "error": None
        }

    def close(self):
        self.running = False
        if self.conn:
            try: self.conn.close()
            except Exception: pass
        if self.sock:
            try: self.sock.close()
            except Exception: pass

def main():
    parser = argparse.ArgumentParser(description="MyOS Host Bridge Daemon")
    parser.add_argument("--host", default="127.0.0.1", help="Bind or connect address")
    parser.add_argument("--port", type=int, default=4445, help="Port for COM2 TCP socket")
    parser.add_argument("--client", action="store_true", help="Connect to QEMU as client (default: listen as server)")
    parser.add_argument("--backend", default=os.environ.get("HOSTBRIDGE_BACKEND", "mock"), choices=["mock", "anthropic", "openai_compat"])
    parser.add_argument("--push-key", default=os.environ.get("HOSTBRIDGE_PUSH_KEY", None), help="Push API key to guest RAM only for direct backend")
    args = parser.parse_args()

    bridge = HostBridge(host=args.host, port=args.port, is_server=not args.client, backend=args.backend, push_key=args.push_key)
    try:
        bridge.start()
    except KeyboardInterrupt:
        print("\n[hostbridge] Terminating...", flush=True)
    finally:
        bridge.close()

if __name__ == "__main__":
    main()
