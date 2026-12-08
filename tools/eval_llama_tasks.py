#!/usr/bin/env python3
"""
Generator & strict validator for:
  1. 200 randomized skill JSON schemas x prompts (GBNF grammar-constrained tool calling)
  2. 30 scripted agent tool-calling tasks (honest eval: without grammar vs with grammar)
"""
import argparse
import json
import random
import sys


def gen_random_schemas(count: int, seed: int = 20261208):
    rng = random.Random(seed)
    skill_prefixes = ["fs", "mem", "net", "calc", "agent", "mail", "doc", "pkg", "sys", "db"]
    skill_verbs = ["read", "write", "list", "search", "delete", "stat", "query", "sync", "run", "fetch"]
    enums_pool = [
        ["low", "medium", "high"],
        ["read", "write", "append"],
        ["json", "text", "csv"],
        ["fast", "balanced", "accurate"],
        ["asc", "desc"],
    ]
    cases = []
    for i in range(count):
        skill = f"{rng.choice(skill_prefixes)}.{rng.choice(skill_verbs)}"
        n_fields = rng.randint(2, 4)
        props = {}
        required = []
        for fidx in range(n_fields):
            fname = f"arg{fidx}_{rng.choice(['path', 'query', 'limit', 'mode', 'flag', 'score', 'tag'])}"
            if fname in props:
                fname = f"{fname}_{fidx}"
            ftype = rng.choice(["string", "integer", "boolean", "enum", "number"])
            if ftype == "string":
                props[fname] = {"type": "string", "minLength": 1, "maxLength": 16}
            elif ftype == "integer":
                props[fname] = {"type": "integer"}
            elif ftype == "number":
                props[fname] = {"type": "number"}
            elif ftype == "boolean":
                props[fname] = {"type": "boolean"}
            elif ftype == "enum":
                props[fname] = {"type": "string", "enum": rng.choice(enums_pool)}
            required.append(fname)

        schema = {
            "type": "object",
            "properties": {
                "tool": {"type": "string", "enum": [skill]},
                "args": {
                    "type": "object",
                    "properties": props,
                    "required": required,
                    "additionalProperties": False,
                },
            },
            "required": ["tool", "args"],
            "additionalProperties": False,
        }
        prompt = (
            f"Call skill {skill} with valid JSON matching the schema. "
            f"Task #{i+1}: invoke {skill} using keys {', '.join(required)}. JSON:"
        )
        cases.append({
            "id": i + 1,
            "prompt": prompt,
            "max_tokens": 160,
            "json_schema": schema,
        })
    return cases


def validate_against_schema(obj, schema) -> tuple[bool, str]:
    t = schema.get("type")
    if t == "object":
        if not isinstance(obj, dict):
            return False, f"expected object, got {type(obj).__name__}"
        props = schema.get("properties", {})
        for req in schema.get("required", []):
            if req not in obj:
                return False, f"missing required key '{req}'"
        if schema.get("additionalProperties") is False:
            for k in obj:
                if k not in props:
                    return False, f"unexpected key '{k}'"
        for k, v in obj.items():
            if k in props:
                ok, err = validate_against_schema(v, props[k])
                if not ok:
                    return False, f"{k}: {err}"
        return True, ""
    elif t == "string":
        if not isinstance(obj, str):
            return False, f"expected string, got {type(obj).__name__}"
        if "enum" in schema and obj not in schema["enum"]:
            return False, f"value '{obj}' not in enum {schema['enum']}"
        if "minLength" in schema and len(obj) < schema["minLength"]:
            return False, f"string shorter than minLength {schema['minLength']}"
        if "maxLength" in schema and len(obj) > schema["maxLength"]:
            return False, f"string longer than maxLength {schema['maxLength']}"
        return True, ""
    elif t == "integer":
        if not (isinstance(obj, int) and not isinstance(obj, bool)):
            return False, f"expected integer, got {type(obj).__name__}"
        return True, ""
    elif t == "number":
        if not ((isinstance(obj, int) or isinstance(obj, float)) and not isinstance(obj, bool)):
            return False, f"expected number, got {type(obj).__name__}"
        return True, ""
    elif t == "boolean":
        if not isinstance(obj, bool):
            return False, f"expected boolean, got {type(obj).__name__}"
        return True, ""
    return True, ""


def gen_30_agent_tasks(with_grammar: bool):
    tool_schema = {
        "type": "object",
        "properties": {
            "tool": {
                "type": "string",
                "enum": ["fs.read", "fs.list", "fs.write", "mem.put", "mem.search", "sys.status"],
            },
            "path": {"type": "string", "minLength": 1, "maxLength": 48},
            "query": {"type": "string", "maxLength": 48},
        },
        "required": ["tool", "path"],
        "additionalProperties": False,
    }
    raw_tasks = [
        ("Read the file /etc/hosts", "fs.read", "/etc/hosts"),
        ("Read /etc/timezone", "fs.read", "/etc/timezone"),
        ("Read /home/hello.c", "fs.read", "/home/hello.c"),
        ("Read /share/docs/sample.txt", "fs.read", "/share/docs/sample.txt"),
        ("Read /etc/memory.conf", "fs.read", "/etc/memory.conf"),
        ("List files in /home", "fs.list", "/home"),
        ("List files in /etc", "fs.list", "/etc"),
        ("List files in /var/models", "fs.list", "/var/models"),
        ("List files in /tmp", "fs.list", "/tmp"),
        ("List files in /bin", "fs.list", "/bin"),
        ("Write a note to /home/out/report.txt", "fs.write", "/home/out/report.txt"),
        ("Write logs to /tmp/run.log", "fs.write", "/tmp/run.log"),
        ("Write summary to /home/out/summary.md", "fs.write", "/home/out/summary.md"),
        ("Write data to /tmp/out.json", "fs.write", "/tmp/out.json"),
        ("Write config to /tmp/app.conf", "fs.write", "/tmp/app.conf"),
        ("Store memory about quarterly budget under /mem/budget", "mem.put", "/mem/budget"),
        ("Store memory about server IP under /mem/server", "mem.put", "/mem/server"),
        ("Store memory about meeting notes under /mem/meeting", "mem.put", "/mem/meeting"),
        ("Store memory about release tag under /mem/release", "mem.put", "/mem/release"),
        ("Store memory about test results under /mem/tests", "mem.put", "/mem/tests"),
        ("Search memory for budget under /mem", "mem.search", "/mem"),
        ("Search memory for password policy under /mem", "mem.search", "/mem"),
        ("Search memory for kernel version under /mem", "mem.search", "/mem"),
        ("Search memory for benchmark numbers under /mem", "mem.search", "/mem"),
        ("Search memory for agent permissions under /mem", "mem.search", "/mem"),
        ("Check system status at /proc/meminfo", "sys.status", "/proc/meminfo"),
        ("Check uptime status at /proc/uptime", "sys.status", "/proc/uptime"),
        ("Check version status at /proc/version", "sys.status", "/proc/version"),
        ("Check agent status at /proc/agents", "sys.status", "/proc/agents"),
        ("Check cpu status at /proc/cpuinfo", "sys.status", "/proc/cpuinfo"),
    ]
    cases = []
    sys_prefix = (
        "You are a MyOS agent. Available tools: fs.read, fs.list, fs.write, mem.put, mem.search, sys.status.\n"
        "Respond ONLY with a single JSON object having keys \"tool\" and \"path\" (no prose, no markdown).\n"
    )
    for idx, (instr, exp_tool, exp_path) in enumerate(raw_tasks, 1):
        rec = {
            "id": idx,
            "prompt": f"{sys_prefix}User: {instr}\nAssistant:",
            "max_tokens": 48,
            "expected_tool": exp_tool,
            "expected_path": exp_path,
        }
        if with_grammar:
            rec["json_schema"] = tool_schema
        cases.append(rec)
    return cases, tool_schema


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("gen-schemas")
    g.add_argument("--count", type=int, default=200)
    g.add_argument("--out", required=True)

    v = sub.add_parser("verify-schemas")
    v.add_argument("--cases", required=True)
    v.add_argument("--outputs", required=True)

    e = sub.add_parser("gen-30")
    e.add_argument("--grammar", choices=["on", "off"], required=True)
    e.add_argument("--out", required=True)

    s = sub.add_parser("score-30")
    s.add_argument("--cases", required=True)
    s.add_argument("--outputs", required=True)

    args = ap.parse_args()
    if args.cmd == "gen-schemas":
        cases = gen_random_schemas(args.count)
        with open(args.out, "w", encoding="utf-8") as f:
            for c in cases:
                f.write(json.dumps(c) + "\n")
        print(f"Generated {len(cases)} randomized skill schemas -> {args.out}")
    elif args.cmd == "verify-schemas":
        cases = [json.loads(line) for line in open(args.cases, encoding="utf-8") if line.strip()]
        outs = []
        for line in open(args.outputs, encoding="utf-8"):
            line = line.strip()
            if line.startswith('{"case":'):
                outs.append(json.loads(line))
        if len(outs) < len(cases):
            print(f"FAIL: got {len(outs)} outputs for {len(cases)} cases")
            sys.exit(1)
        valid = 0
        failures = []
        for c, o in zip(cases, outs):
            txt = o.get("text", "")
            try:
                parsed = json.loads(txt)
            except Exception as ex:
                failures.append((c["id"], f"invalid JSON: {ex} raw={txt!r}"))
                continue
            ok, err = validate_against_schema(parsed, c["json_schema"])
            if ok:
                valid += 1
            else:
                failures.append((c["id"], f"schema mismatch: {err} raw={txt!r}"))
        print(f"GRAMMAR_SCHEMA_VERIFY valid={valid}/{len(cases)} ({100.0*valid/len(cases):.1f}%)")
        for fid, msg in failures[:5]:
            print(f"  FAIL case {fid}: {msg}")
        sys.exit(0 if valid == len(cases) else 1)
    elif args.cmd == "gen-30":
        cases, _ = gen_30_agent_tasks(args.grammar == "on")
        with open(args.out, "w", encoding="utf-8") as f:
            for c in cases:
                f.write(json.dumps(c) + "\n")
        print(f"Generated {len(cases)} agent tasks (grammar={args.grammar}) -> {args.out}")
    elif args.cmd == "score-30":
        _, tool_schema = gen_30_agent_tasks(True)
        cases = [json.loads(line) for line in open(args.cases, encoding="utf-8") if line.strip()]
        outs = []
        for line in open(args.outputs, encoding="utf-8"):
            line = line.strip()
            if line.startswith('{"case":'):
                outs.append(json.loads(line))
        n = min(len(cases), len(outs))
        json_ok = 0
        schema_ok = 0
        tool_ok = 0
        exact_ok = 0
        for c, o in zip(cases[:n], outs[:n]):
            txt = o.get("text", "").strip()
            try:
                parsed = json.loads(txt)
                json_ok += 1
            except Exception:
                continue
            ok, _ = validate_against_schema(parsed, tool_schema)
            if ok:
                schema_ok += 1
            if parsed.get("tool") == c["expected_tool"]:
                tool_ok += 1
                if parsed.get("path") == c["expected_path"]:
                    exact_ok += 1
        print(
            f"EVAL30_RESULT total={n} json_valid={json_ok}/{n} ({100.0*json_ok/n:.1f}%) "
            f"schema_valid={schema_ok}/{n} ({100.0*schema_ok/n:.1f}%) "
            f"tool_acc={tool_ok}/{n} ({100.0*tool_ok/n:.1f}%) "
            f"exact_acc={exact_ok}/{n} ({100.0*exact_ok/n:.1f}%)"
        )


if __name__ == "__main__":
    main()
