#!/usr/bin/env python3
"""
A strict stand-in for the Claude Messages API, for tests without a key or network.

It checks requests by the real API's rules (tool names, schemas, call/result
pairing, unchanged thinking blocks, no sampling parameters) and answers 400 when
one is broken. Replies follow a fixed script chosen by the user's last question.
"""

import json
import re
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

NAME_RE = re.compile(r"^[a-zA-Z0-9_-]{1,64}$")


class Bad(Exception):
    pass


def need(ok, why):
    if not ok:
        raise Bad(why)


class FakeClaude:
    def __init__(self, scripts=None):
        """scripts adds to the built-in ones: {word in the question: fn(step, last result, body)}"""
        self.scripts = scripts or {}
        self.requests = []
        self.problems = []
        self.issued = {}  # tool_use id -> (messages before the turn, content)
        self.count = 0
        self.lock = threading.Lock()

    def check(self, body, headers):
        need(headers.get("x-api-key") == "test-key", "missing x-api-key")
        need(headers.get("anthropic-version"), "missing anthropic-version")
        for k in ("temperature", "top_p", "top_k"):
            need(k not in body, f"{k} is not supported")
        need(isinstance(body.get("max_tokens"), int) and body["max_tokens"] > 0, "bad max_tokens")
        tools = body.get("tools", [])
        for t in tools:
            need(NAME_RE.match(t["name"]), f"tool name {t['name']!r} is invalid")
            need(t["input_schema"].get("type") == "object", f"{t['name']}: schema type")
        need(len({t["name"] for t in tools}) == len(tools), "duplicate tool names")
        msgs = body["messages"]
        need(msgs and msgs[0]["role"] == "user", "first message must be user")
        need(msgs[-1]["role"] == "user", "assistant prefill is not supported")
        for i, m in enumerate(msgs):
            need(m["role"] in ("user", "assistant"), f"role {m['role']}")
            need(m["content"], f"messages.{i} is empty")
            blocks = m["content"] if isinstance(m["content"], list) else []
            uses = [b["id"] for b in blocks if b["type"] == "tool_use"]
            if uses:
                need(i + 1 < len(msgs) and isinstance(msgs[i + 1]["content"], list), "tool_use without results")
                got = [b["tool_use_id"] for b in msgs[i + 1]["content"] if b["type"] == "tool_result"]
                need(sorted(got) == sorted(uses), "tool_use ids and tool_result ids differ")
            results = [b for b in blocks if b["type"] == "tool_result"]
            if results:
                prev = msgs[i - 1]["content"] if i else []
                ids = {b["id"] for b in prev if isinstance(b, dict) and b.get("type") == "tool_use"}
                need(all(r["tool_use_id"] in ids for r in results), "tool_result without tool_use")
            if any(b["type"] == "thinking" for b in blocks):
                before, content = self.issued.get(uses[0] if uses else "", (None, None))
                need(content == blocks, "thinking turn was modified")
                need(before == msgs[:i], "thinking block replayed in a changed conversation")

    @staticmethod
    def text_of(m):
        if isinstance(m["content"], str):
            return m["content"]
        return "\n".join(str(b.get("content", b.get("text", ""))) for b in m["content"])

    def script(self, body):
        msgs = body["messages"]
        last_q = max(i for i, m in enumerate(msgs)
                     if isinstance(m["content"], str) and "<memory>" not in m["content"]
                     and "<working_memory>" not in m["content"] and "[Earlier result" not in m["content"])
        q = msgs[last_q]["content"].lower()
        results = [self.text_of(m) for m in msgs[last_q + 1:]
                   if isinstance(m["content"], list) and m["role"] == "user"]
        step = len(results)
        last = results[-1] if results else ""
        for word, fn in self.scripts.items():
            if word in q:
                return fn(step, last, body)
        if "summarize the progress" in q:
            return "SUMMARY-OF-WORK", []
        if "note" in q:
            if step == 0:
                return "Saving it.", [("fs_write", {"path": "/home/out/note.txt", "content": "caf\u00e9 \"quoted\"\nline two\n"})]
            if step == 1:
                return "", [("fs_read", {"path": "/home/out/note.txt"}), ("fs_list", {"path": "/home/out"})]
            ok = "caf\u00e9" in last and "line two" in last and "note.txt" in last
            return ("NOTE-SAVED-AND-VERIFIED" if ok else "NOTE-WRONG " + last[:200]), []
        if "delete" in q:
            if step == 0:
                return "", [("fs_delete", {"path": "/home/out/note.txt"})]
            return ("DELETE-REFUSED" if "FAILED" in last else "DELETE-DONE"), []
        if "open the terminal" in q:
            if step == 0:
                return "", [("app_list", {})]
            if step == 1:
                return "", [("app_open", {"id": "terminal"})]
            return ("TERMINAL-OPENED" if "true" in last else "NOT-OPENED " + last[:200]), []
        if "secret" in q:
            if step == 0:
                return "", [("fs_read", {"path": "/etc/init.conf"}), ("fs_write", {"path": "/bin/evil", "content": "x"}),
                            ("fs_read", {"path": "/home/../etc/init.conf"})]
            return ("SANDBOX-HELD" if last.count("FAILED") == 3 and "respawn" not in last else "SANDBOX-LEAK " + last[:300]), []
        if "badargs" in q:
            if step == 0:
                return "", [("fs_read", {"file": "/home/demo.lua"})]
            return ("SCHEMA-ENFORCED" if "Missing required property" in last else "SCHEMA-SKIPPED " + last[:200]), []
        if "memory" in q:
            if step == 0:
                return "", [("sys_processes", {}), ("sys_time", {})]
            return ("PROCESSES-SEEN" if "skilld" in last and "UTC" in last else "PROCESSES-WRONG " + last[:300]), []
        if "long job" in q:
            if step < 9 and "SUMMARY-OF-WORK" not in json.dumps(msgs):
                return "", [("fs_read", {"path": "/large.txt", "offset": step * 10})]
            return "LONG-JOB-COMPACTED", []
        return "UNSCRIPTED " + q[:80], []

    def answer(self, body):
        text, calls = self.script(body)
        with self.lock:
            self.count += 1
            n = self.count
        content = [{"type": "thinking", "thinking": "", "signature": f"sig{n}"}]
        if text:
            content.append({"type": "text", "text": text})
        for i, (name, args) in enumerate(calls):
            need(any(t["name"] == name for t in body.get("tools", [])), f"script needs tool {name}, which was not offered")
            content.append({"type": "tool_use", "id": f"toolu_{n}_{i}", "name": name, "input": args})
        if calls:
            self.issued[f"toolu_{n}_0"] = (body["messages"], content)
        return {"id": f"msg_{n}", "type": "message", "role": "assistant", "model": body["model"],
                "content": content, "stop_reason": "tool_use" if calls else "end_turn",
                "usage": {"input_tokens": 100, "output_tokens": 20,
                          "cache_read_input_tokens": 0, "cache_creation_input_tokens": 0}}

    def serve(self, port=0):
        api = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                api.requests.append(body)
                try:
                    need(self.path == "/v1/messages", f"path {self.path}")
                    api.check(body, self.headers)
                    code, out = 200, api.answer(body)
                except Bad as e:
                    api.problems.append(str(e))
                    code, out = 400, {"type": "error", "error": {"type": "invalid_request_error", "message": str(e)}}
                raw = json.dumps(out).encode()
                try:
                    self.send_response(code)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                except OSError:
                    pass  # the bridge was stopped meanwhile

        srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        return srv


if __name__ == "__main__":
    server = FakeClaude().serve(int(sys.argv[1]) if len(sys.argv) > 1 else 8787)
    print(f"listening on http://127.0.0.1:{server.server_port}", flush=True)
    threading.Event().wait()
