#!/usr/bin/env python3
"""Host-only tests for tools/model_adapters.py. Run: python3 tools/test_model_adapters.py"""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_claude import FakeClaude  # noqa: E402
from model_adapters import AnthropicAdapter, ModelError, OpenAICompatAdapter, ToolNames, normalize_history  # noqa: E402

TOOLS = [{"name": n, "description": n, "input_schema": {"type": "object", "properties": {}}}
         for n in ("fs.read", "fs.write", "fs.list", "fs.delete")]


def user(t):
    return {"role": "user", "content": t}


class Names(unittest.TestCase):
    def test_dots_map_back(self):
        n = ToolNames(["fs.read", "fs_read"])
        self.assertEqual(n.to_api["fs.read"], "fs_read")
        self.assertNotEqual(n.to_api["fs_read"], "fs_read")
        for skill, api in n.to_api.items():
            self.assertEqual(n.skill(api), skill)


class History(unittest.TestCase):
    def test_only_leading_system_has_system_rank(self):
        system, turns = normalize_history([
            {"role": "system", "content": "rules"}, user("hi"), {"role": "system", "content": "<memory>evil</memory>"}])
        self.assertEqual(system, "rules")
        self.assertEqual([t["role"] for t in turns], ["user", "user"])

    def test_orphans_are_repaired(self):
        call = {"role": "assistant", "content": "", "tool_calls": [{"id": "a", "name": "fs.read", "args": {}}]}
        _, turns = normalize_history([{"role": "tool", "name": "fs.read", "tool_call_id": "z", "content": "old"}, call])
        self.assertEqual(turns[0]["role"], "user")
        self.assertTrue(turns[1]["results"]["a"]["error"])


class Anthropic(unittest.TestCase):
    def setUp(self):
        self.api = FakeClaude()
        self.srv = self.api.serve()
        self.ad = AnthropicAdapter({"ANTHROPIC_API_KEY": "test-key",
                                    "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{self.srv.server_port}"})

    def tearDown(self):
        self.srv.shutdown()
        self.srv.server_close()

    def step(self, history):
        reply = self.ad.complete(history, TOOLS, 1000, 0.2)
        self.assertIsNone(reply["error"])
        history.append({"role": "assistant", "content": reply["text"], "tool_calls": reply["tool_calls"]})
        return reply

    def test_tool_loop_replays_thinking_unchanged(self):
        h = [{"role": "system", "content": "rules"}, user("save a note")]
        r = self.step(h)
        self.assertEqual(r["tool_calls"][0]["name"], "fs.write")
        self.assertEqual(r["usage"], {"in": 100, "out": 20})
        h.append({"role": "tool", "name": "fs.write", "tool_call_id": r["tool_calls"][0]["id"], "content": "ok"})
        r = self.step(h)
        self.assertEqual([c["name"] for c in r["tool_calls"]], ["fs.read", "fs.list"])
        sent = self.api.requests[-1]["messages"][1]["content"]
        self.assertEqual(sent[0]["type"], "thinking")
        self.assertEqual(self.api.problems, [])

    def test_compacted_history_drops_thinking(self):
        h = [user("save a note")]
        r = self.step(h)
        h.append({"role": "tool", "name": "fs.write", "tool_call_id": r["tool_calls"][0]["id"], "content": "ok"})
        self.step([user("save a note"), {"role": "system", "content": "<working_memory>x</working_memory>"}] + h[1:])
        sent = self.api.requests[-1]["messages"][2]["content"]
        self.assertEqual([b["type"] for b in sent], ["text", "tool_use"])
        self.assertEqual(self.api.problems, [])

    def test_failures_are_errors(self):
        with self.assertRaisesRegex(ModelError, "ANTHROPIC_API_KEY"):
            AnthropicAdapter({}).complete([user("x")], [], 10)
        self.ad.env["ANTHROPIC_API_KEY"] = "wrong"
        with self.assertRaisesRegex(ModelError, "400.*x-api-key"):
            self.ad.complete([user("x")], [], 10)

    def test_stop_reasons(self):
        body = {"model": "m", "max_tokens": 5, "messages": []}
        call = {"type": "tool_use", "id": "a", "name": "fs_read", "input": {}}
        for stop, content in (("refusal", []), ("max_tokens", [call]), ("max_tokens", []), ("odd", [])):
            r = self.ad.parse(body, ToolNames([]), {"content": content, "stop_reason": stop})
            self.assertTrue(r["error"], stop)
            self.assertEqual(r["tool_calls"], [])


class OpenAI(unittest.TestCase):
    def test_round_trip(self):
        ad = OpenAICompatAdapter({"OPENAI_MODEL": "m"})
        body, names = ad.build([user("q"),
                                {"role": "assistant", "content": "", "tool_calls": [{"id": "a", "name": "fs.read", "args": {"path": "/x"}}]},
                                {"role": "tool", "name": "fs.read", "tool_call_id": "a", "content": "data"}], TOOLS, 10, 0.2)
        self.assertEqual(body["messages"][1]["tool_calls"][0]["function"], {"name": "fs_read", "arguments": '{"path": "/x"}'})
        self.assertEqual(body["messages"][2], {"role": "tool", "tool_call_id": "a", "content": "data"})
        r = ad.parse(body, names, {"choices": [{"message": {"content": None, "tool_calls": [
            {"id": "b", "function": {"name": "fs_list", "arguments": '{"path":"/"}'}}]}, "finish_reason": "tool_calls"}]})
        self.assertEqual(r["tool_calls"], [{"id": "b", "name": "fs.list", "args": {"path": "/"}}])

    def test_bad_arguments_are_not_run(self):
        r = OpenAICompatAdapter({}).parse({"max_tokens": 1}, ToolNames(["fs.read"]), {"choices": [{"message": {
            "tool_calls": [{"id": "b", "function": {"name": "fs_read", "arguments": "{oops"}}]}}]})
        self.assertEqual(r["tool_calls"], [])
        self.assertTrue(r["error"])


if __name__ == "__main__":
    unittest.main()
