#!/usr/bin/env python3
"""Compile administrator-authored flow rules into the bounded MyOS kernel ABI."""
import argparse
import posixpath
import re
import struct
from pathlib import Path

BUILTIN_TAGS = {
    "UNTRUSTED_NET": 0, "UNTRUSTED_FILE": 1, "UNTRUSTED_USER_APP": 2,
    "SECRET": 3, "PII": 4, "MODEL_OUTPUT": 5,
}
EFFECTS = {"allow": 0, "require_approval": 1, "deny": 2}
KINDS = {"class": 0, "syscall": 1, "skill": 2}
MAX_SOURCES = 32
MAX_RULES = 128


def lines(path):
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if line:
            yield number, line


def field(value, size):
    raw = value.encode("utf-8")
    if not raw or len(raw) >= size or b"\0" in raw:
        raise ValueError(f"field too long or invalid: {value!r}")
    return raw


def mask(names, tags):
    result = 0
    for name in names.split(","):
        if name not in tags:
            raise ValueError(f"unknown label {name!r}")
        result |= 1 << tags[name]
    return result


def compile_directory(directory):
    tags = dict(BUILTIN_TAGS)
    for line_number, line in lines(directory / "tags.conf"):
        name, bit_text = line.split()
        bit = int(bit_text)
        if not re.fullmatch(r"[A-Z][A-Z0-9_]*", name) or not 0 <= bit < 32:
            raise ValueError(f"tags.conf:{line_number}: invalid tag")
        if name in tags and tags[name] != bit:
            raise ValueError(f"tags.conf:{line_number}: cannot change existing bit")
        if name not in tags and bit in tags.values():
            raise ValueError(f"tags.conf:{line_number}: duplicate bit")
        tags[name] = bit

    sources = []
    for number, line in lines(directory / "sources.conf"):
        path, names = line.split()
        if not path.startswith("/") or posixpath.normpath(path) != path or path.startswith("//"):
            raise ValueError(f"sources.conf:{number}: source must be canonical and absolute")
        sources.append(struct.pack("<I256s", mask(names, tags), field(path, 256)))

    rules = []
    for path in sorted(directory.glob("*.policy")):
        for number, line in lines(path):
            match = re.fullmatch(r"(deny|require_approval|allow)\s+sink=(\S+)\s+when taint has (\S+)(?:\s+with declassify=(\S+))?", line)
            if not match:
                raise ValueError(f"{path.name}:{number}: invalid rule syntax")
            action, selector, labels, clear = match.groups()
            kind, sep, name = selector.partition(":")
            if not sep:
                kind, name = "class", selector
            if kind not in KINDS or not re.fullmatch(r"[a-zA-Z0-9_.-]+", name):
                raise ValueError(f"{path.name}:{number}: invalid selector")
            if clear and action != "allow":
                raise ValueError(f"{path.name}:{number}: only allow may specify declassification")
            rules.append(struct.pack("<IIBBH64s", mask(labels, tags), mask(clear, tags) if clear else 0,
                                     EFFECTS[action], KINDS[kind], 0, field(name, 64)))
    if len(sources) > MAX_SOURCES or len(rules) > MAX_RULES:
        raise ValueError("flow configuration exceeds kernel limits")
    return struct.pack("<4sHHII", b"IFC1", 1, 0, len(sources), len(rules)) + b"".join(sources + rules)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        data = compile_directory(args.directory)
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
    args.output.write_bytes(data)
    print(f"Compiled flow configuration: {len(data)} bytes")


if __name__ == "__main__":
    main()
