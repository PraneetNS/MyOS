#!/usr/bin/env python3
"""
Translate the MyOS agent conversation format to and from real model APIs.

The guest speaks one small neutral format over COM2:

  messages: [{"role": "system"|"user"|"assistant"|"tool", "content": str,
              "tool_calls": [{"id", "name", "args"}],   (assistant, optional)
              "tool_call_id": str, "name": str}]        (tool)
  tools:    [{"name", "description", "input_schema"}]

  reply:    {"text", "tool_calls": [{"id", "name", "args"}],
             "usage": {"in", "out"}, "error"}

Standard library only, so the bridge runs on any host with Python 3.
"""

import hashlib
import json
import os
import re
import threading
import time
import urllib.error
import urllib.request
from collections import OrderedDict

DEFAULT_ANTHROPIC_MODEL = "claude-opus-5-6"
DEFAULT_ANTHROPIC_EFFORT = "medium"
DEFAULT_OPENAI_MODEL = "gpt-4o-mini"

# The guest gives up after 55 s (BRIDGE_TIMEOUT_MS), so answer before that.
HTTP_TIMEOUT_S = 50.0
RETRY_STATUS = {429, 500, 502, 503, 529}
MISSING_RESULT = "No result was recorded for this call."


class ModelError(Exception):
    """A failure that the guest should see as an error, not as an answer."""


def _digest(value) -> str:
    raw = json.dumps(value, sort_keys=True, ensure_ascii=False)
    return hashlib.sha256(raw.encode("utf-8", "replace")).hexdigest()


def as_schema(schema) -> dict:
    """Model APIs require an object schema with properties."""
    out = dict(schema) if isinstance(schema, dict) else {}
    out["type"] = "object"
    if not isinstance(out.get("properties"), dict):
        out["properties"] = {}
    return out


class ToolNames:
    """MyOS skills contain dots ("fs.read"). Model APIs only allow [a-zA-Z0-9_-]."""

    def __init__(self, names):
        self.to_api = {}
        self.to_skill = {}
        for name in names:
            self.add(name)

    def add(self, name: str) -> str:
        if name in self.to_api:
            return self.to_api[name]
        base = re.sub(r"[^a-zA-Z0-9_-]", "_", name)[:60] or "tool"
        api, n = base, 2
        while api in self.to_skill:
            api, n = f"{base}_{n}", n + 1
        self.to_api[name] = api
        self.to_skill[api] = name
        return api

    def skill(self, api: str) -> str:
        return self.to_skill.get(api, api)


def normalize_history(messages):
    """
    Split off the leading system prompt and repair call/result pairing.

    The guest compacts long conversations, which can separate a tool call from
    its result. Model APIs reject that, so a result without its call becomes
    labelled text and a call without its result gets an error result.
    System messages after the start (recalled memory, summaries) stay in place
    as user text: they can quote untrusted data and must not gain system rank.
    """
    system, turns = [], []
    leading = True
    for m in messages:
        role = m.get("role", "user")
        content = m.get("content") or ""
        if role == "system" and leading:
            if content:
                system.append(content)
            continue
        leading = False
        if role == "assistant":
            calls = [
                {"id": str(c["id"]), "name": str(c["name"]),
                 "args": c["args"] if isinstance(c.get("args"), dict) else {}}
                for c in (m.get("tool_calls") or [])
                if isinstance(c, dict) and c.get("id") and c.get("name")
            ]
            if content or calls:
                turns.append({"role": "assistant", "text": content, "calls": calls, "results": {}})
        elif role == "tool":
            cid = str(m.get("tool_call_id") or "")
            last = turns[-1] if turns else None
            if (last and last["role"] == "assistant" and cid not in last["results"]
                    and any(c["id"] == cid for c in last["calls"])):
                last["results"][cid] = {"content": content, "error": bool(m.get("is_error"))}
            else:
                turns.append({"role": "user", "text": f"[Earlier result of {m.get('name', 'tool')}]\n{content}"})
        elif content:
            turns.append({"role": "user", "text": content})
    for t in turns:
        for c in t.get("calls", []):
            t["results"].setdefault(c["id"], {"content": MISSING_RESULT, "error": True})
    return "\n\n".join(system), turns


def post_json(url, headers, body, timeout=HTTP_TIMEOUT_S):
    """POST with one retry on overload. Errors carry the API's own message."""
    data = json.dumps(body).encode("utf-8")
    deadline = time.monotonic() + timeout
    for attempt in (0, 1):
        req = urllib.request.Request(
            url, data=data, headers={"Content-Type": "application/json", **headers})
        try:
            left = max(1.0, deadline - time.monotonic())
            with urllib.request.urlopen(req, timeout=left) as resp:
                return json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            raw = e.read().decode("utf-8", "replace")
            if attempt == 0 and e.code in RETRY_STATUS and deadline - time.monotonic() > 10:
                time.sleep(2)
                continue
            try:
                err = json.loads(raw).get("error")
                detail = err.get("message") if isinstance(err, dict) else err
            except (ValueError, AttributeError):
                detail = None
            raise ModelError(f"model API HTTP {e.code}: {str(detail or raw)[:300]}") from None
        except (urllib.error.URLError, TimeoutError, OSError) as e:
            raise ModelError(f"model API unreachable: {getattr(e, 'reason', e)}") from None
        except ValueError:
            raise ModelError("model API returned invalid JSON") from None


class AnthropicAdapter:
    """Claude Messages API with tool use."""

    MAX_REMEMBERED = 256

    def __init__(self, env=None):
        self.env = os.environ if env is None else env
        # First tool-call id -> (digest of everything before the turn, raw content).
        self._turns = OrderedDict()
        self._lock = threading.Lock()

    def _headers(self):
        headers = {"anthropic-version": "2023-06-01"}
        if self.env.get("ANTHROPIC_API_KEY"):
            headers["x-api-key"] = self.env["ANTHROPIC_API_KEY"]
        elif self.env.get("ANTHROPIC_AUTH_TOKEN"):
            headers["Authorization"] = "Bearer " + self.env["ANTHROPIC_AUTH_TOKEN"]
        else:
            raise ModelError("Missing ANTHROPIC_API_KEY (or ANTHROPIC_AUTH_TOKEN) on the host")
        return headers

    def build(self, messages, tools, max_tokens):
        system, turns = normalize_history(messages)
        names = ToolNames(t["name"] for t in tools)
        body = {
            "model": self.env.get("ANTHROPIC_MODEL") or DEFAULT_ANTHROPIC_MODEL,
            "max_tokens": max_tokens,
            "cache_control": {"type": "ephemeral"},
        }
        effort = self.env.get("ANTHROPIC_EFFORT", DEFAULT_ANTHROPIC_EFFORT)
        if effort:
            body["output_config"] = {"effort": effort}
        if system:
            body["system"] = system
        if tools:
            body["tools"] = [
                {"name": names.to_api[t["name"]],
                 "description": t.get("description", ""),
                 "input_schema": as_schema(t.get("input_schema"))}
                for t in tools
            ]
        out = []
        for t in turns:
            if t["role"] == "user":
                out.append({"role": "user", "content": t["text"]})
                continue
            out.append({"role": "assistant", "content": self._assistant_content(body, out, t, names)})
            if t["calls"]:
                results = []
                for c in t["calls"]:
                    r = t["results"][c["id"]]
                    block = {"type": "tool_result", "tool_use_id": c["id"], "content": r["content"]}
                    if r["error"]:
                        block["is_error"] = True
                    results.append(block)
                out.append({"role": "user", "content": results})
        if not out or out[0]["role"] != "user":
            out.insert(0, {"role": "user", "content": "Continue."})
        body["messages"] = out
        return body, names

    @staticmethod
    def _prefix(body, messages):
        return _digest([body["model"], body.get("system"), body.get("tools"), messages])

    def _assistant_content(self, body, before, turn, names):
        """
        Replay the turn exactly as the model wrote it, thinking blocks included,
        while the conversation before it is unchanged. Thinking blocks are only
        valid in the conversation that produced them, so after the guest
        compacts its history the turn is rebuilt from text and calls alone.
        """
        if turn["calls"]:
            with self._lock:
                seen = self._turns.get(turn["calls"][0]["id"])
            if seen and seen[0] == self._prefix(body, before):
                return seen[1]
        content = [{"type": "text", "text": turn["text"]}] if turn["text"] else []
        content += [{"type": "tool_use", "id": c["id"], "name": names.add(c["name"]), "input": c["args"]}
                    for c in turn["calls"]]
        return content

    def parse(self, body, names, data):
        content = data.get("content") or []
        text = "".join(b.get("text", "") for b in content if b.get("type") == "text")
        usage = data.get("usage") or {}
        used = {
            "in": sum(usage.get(k) or 0 for k in
                      ("input_tokens", "cache_read_input_tokens", "cache_creation_input_tokens")),
            "out": usage.get("output_tokens") or 0,
        }
        stop = data.get("stop_reason")
        reply = {"text": text, "tool_calls": [], "usage": used, "error": None}
        if stop == "tool_use":
            reply["tool_calls"] = [
                {"id": b["id"], "name": names.skill(b["name"]), "args": b.get("input") or {}}
                for b in content if b.get("type") == "tool_use"
            ]
            if reply["tool_calls"]:
                with self._lock:
                    self._turns[reply["tool_calls"][0]["id"]] = (
                        self._prefix(body, body["messages"]), content)
                    while len(self._turns) > self.MAX_REMEMBERED:
                        self._turns.popitem(last=False)
        elif stop == "refusal":
            reply["error"] = "the model declined this request"
        elif stop == "max_tokens" and (not text or any(b.get("type") == "tool_use" for b in content)):
            reply["error"] = f"the model ran out of output tokens (max_tokens={body['max_tokens']})"
        elif stop not in ("end_turn", "stop_sequence", "max_tokens"):
            reply["error"] = f"the model stopped unexpectedly ({stop})"
        return reply

    def complete(self, messages, tools, max_tokens, temperature=None):
        # Current Claude models reject sampling parameters, so temperature is unused.
        headers = self._headers()
        body, names = self.build(messages, tools, max_tokens)
        base = (self.env.get("ANTHROPIC_BASE_URL") or "https://api.anthropic.com").rstrip("/")
        return self.parse(body, names, post_json(base + "/v1/messages", headers, body))


class OpenAICompatAdapter:
    """Chat Completions servers: OpenAI, Ollama, llama.cpp server, vLLM, LM Studio."""

    def __init__(self, env=None):
        self.env = os.environ if env is None else env

    def build(self, messages, tools, max_tokens, temperature):
        system, turns = normalize_history(messages)
        names = ToolNames(t["name"] for t in tools)
        out = [{"role": "system", "content": system}] if system else []
        for t in turns:
            if t["role"] == "user":
                out.append({"role": "user", "content": t["text"]})
                continue
            msg = {"role": "assistant", "content": t["text"]}
            if t["calls"]:
                msg["tool_calls"] = [
                    {"id": c["id"], "type": "function",
                     "function": {"name": names.add(c["name"]), "arguments": json.dumps(c["args"])}}
                    for c in t["calls"]
                ]
            out.append(msg)
            for c in t["calls"]:
                out.append({"role": "tool", "tool_call_id": c["id"],
                            "content": t["results"][c["id"]]["content"]})
        body = {
            "model": self.env.get("OPENAI_MODEL") or DEFAULT_OPENAI_MODEL,
            "messages": out,
            "max_tokens": max_tokens,
        }
        if temperature is not None:
            body["temperature"] = temperature
        if tools:
            body["tools"] = [
                {"type": "function",
                 "function": {"name": names.to_api[t["name"]],
                              "description": t.get("description", ""),
                              "parameters": as_schema(t.get("input_schema"))}}
                for t in tools
            ]
        return body, names

    def parse(self, body, names, data):
        choices = data.get("choices") or []
        if not choices:
            raise ModelError("model API returned no choices")
        msg = choices[0].get("message") or {}
        usage = data.get("usage") or {}
        reply = {
            "text": msg.get("content") or "",
            "tool_calls": [],
            "usage": {"in": usage.get("prompt_tokens") or 0, "out": usage.get("completion_tokens") or 0},
            "error": None,
        }
        for i, c in enumerate(msg.get("tool_calls") or []):
            fn = c.get("function") or {}
            args = fn.get("arguments")
            if isinstance(args, str):
                try:
                    args = json.loads(args or "{}")
                except ValueError:
                    args = None
            if not isinstance(args, dict):
                reply["tool_calls"] = []
                reply["error"] = f"the model wrote invalid arguments for {fn.get('name')}"
                break
            reply["tool_calls"].append({
                "id": c.get("id") or f"call_{_digest(data)[:12]}_{i}",
                "name": names.skill(fn.get("name", "")),
                "args": args,
            })
        if choices[0].get("finish_reason") == "length" and not reply["text"] and not reply["error"]:
            reply["tool_calls"] = []
            reply["error"] = f"the model ran out of output tokens (max_tokens={body['max_tokens']})"
        return reply

    def complete(self, messages, tools, max_tokens, temperature=None):
        base = (self.env.get("OPENAI_BASE_URL") or "https://api.openai.com/v1").rstrip("/")
        if not base.endswith("/chat/completions"):
            base += "/chat/completions"
        key = self.env.get("OPENAI_API_KEY")
        if not key and base.startswith("https://api.openai.com/"):
            raise ModelError("Missing OPENAI_API_KEY on the host")
        headers = {"Authorization": f"Bearer {key}"} if key else {}
        body, names = self.build(messages, tools, max_tokens, temperature)
        return self.parse(body, names, post_json(base, headers, body))
