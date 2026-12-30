#!/usr/bin/env python3
"""check_docs.py finds a page that is too old, unlabelled, or names something that does not exist"""

import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import check_docs  # noqa: E402


def git(*args):
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false", *args],
                   cwd=check_docs.ROOT, check=True, capture_output=True)


def head():
    return check_docs.git("rev-parse", "--short", "HEAD").stdout.strip()


def expect(name, body, want):
    path = os.path.join(check_docs.ROOT, "docs", "page.md")
    with open(path, "w", encoding="utf-8") as f:
        f.write("# Page\n\n" + body)
    got = check_docs.check(path)
    if (want is None) != (not got) or (want and want not in got[0]):
        sys.exit(f"FAILED: {name}: {got}")
    print(f"ok: {name}")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        check_docs.ROOT = tmp
        os.makedirs(os.path.join(tmp, "docs"))
        os.makedirs(os.path.join(tmp, "src"))
        with open(os.path.join(tmp, "src", "real.c"), "w", encoding="utf-8") as f:
            f.write("\n")
        git("init", "-q")
        git("add", "-A")
        git("commit", "-q", "-m", "start")
        git("tag", "v0.0.9")
        git("commit", "-q", "--allow-empty", "-m", "the page is verified here")
        line = f"> **Verified against:** v0.1.0 ({head()})\n\n"
        expect("no label", "text\n", "has no line")
        expect("current", line + "See `src/real.c`.\n", None)
        expect("a file that is gone", line + "See `src/gone.c`.\n", "src/gone.c")
        expect("a page that is gone", line + "See [this](gone.md).\n", "gone.md")
        expect("a heading that is gone", line + "See [this](#gone).\n", "no such heading")
        expect("an unknown commit", "> **Verified against:** v9 (abcdef1)\n", "not in the history")
        expect("historical, with old names", "> **Historical:** of v0.1\n\nSee `src/gone.c`.\n", None)
        for n in (1, 2, 3):
            git("commit", "-q", "--allow-empty", "-m", f"release {n}")
            git("tag", f"v0.{n}.0")
            expect(f"{n} releases later", line, "verified before 3 releases" if n == 3 else None)
        line = f"> **Verified against:** v0.3.0 ({head()})\n\n"
        expect("verified again", line, None)
    print("DOCS CHECK TESTS PASSED")


if __name__ == "__main__":
    main()
