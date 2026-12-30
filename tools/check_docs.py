#!/usr/bin/env python3
"""
Are the pages in docs/ still true? Each one states near its top what it is:

    > **Verified against:** v0.10.0-86-gd11a467 (d11a467)
    > **Historical:** describes v0.7, not kept up to date
    > **Design:** not built yet

A verified page fails when three or more releases came out after that commit: somebody has to read it
again, correct it, and run `tools/check_docs.py --verify docs/page.md`. It also fails when it names a
file or links to a page that does not exist. Historical and design pages are only checked for their label.

Usage: check_docs.py            check all pages (needs the whole history and the tags)
       check_docs.py --verify PAGE...   state that you checked these pages against HEAD
"""

import glob
import os
import re
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
MAX_RELEASES = 3
VERIFIED = re.compile(r"^> \*\*Verified against:\*\* \S+ \(([0-9a-f]{7,40})\)$", re.M)
HISTORICAL = re.compile(r"^> \*\*(?:Historical|Design):\*\* \S.*$", re.M)
FILE = re.compile(r"`((?:src|boot|userland|libmyos|tools|demo|examples|ports)/[\w./-]*\w)(?::\d+)?`")
LINK = re.compile(r"\]\((?!https?:|mailto:)([^)#\s]*)(#[^)\s]*)?\)")


def git(*args):
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, check=False)


def slug(heading):
    return re.sub(r"[^\w\- ]", "", re.sub(r"[`*]", "", heading.strip().lower())).replace(" ", "-")


def anchors(path):
    with open(path, encoding="utf-8") as f:
        text = re.sub(r"```.*?```", "", f.read(), flags=re.S)
    return {slug(h) for h in re.findall(r"^#+ (.+)$", text, re.M)}


def releases_after(commit):
    """Release tags in the history of HEAD that do not contain in it the work before `commit`"""
    tags = [t for t in git("tag", "--merged", "HEAD", "--list", "v[0-9]*.[0-9]*.[0-9]*").stdout.split()]
    return [t for t in tags if git("merge-base", "--is-ancestor", commit, t).returncode == 0
            and git("rev-parse", t + "^{commit}").stdout.strip() != git("rev-parse", commit + "^{commit}").stdout.strip()]


def references(page, text):
    problems = []
    here = os.path.dirname(page)
    for name in sorted(set(FILE.findall(text))):
        if not glob.glob(os.path.join(ROOT, name)) and not re.search(r"\.(o|elf|a|bin|log)$", name):
            problems.append(f"names {name}, which does not exist")
    for target, anchor in LINK.findall(text):
        path = os.path.normpath(os.path.join(here, target)) if target else page
        if not os.path.exists(path):
            problems.append(f"links to {target}, which does not exist")
        elif anchor and path.endswith(".md") and anchor[1:] not in anchors(path):
            problems.append(f"links to {target}{anchor}, which has no such heading")
    return problems


def check(page):
    with open(page, encoding="utf-8") as f:
        text = f.read()
    head = "\n".join(text.splitlines()[:8])
    if HISTORICAL.search(head):
        return []
    state = VERIFIED.search(head)
    if not state:
        return ["has no line `> **Verified against:** version (commit)`, `> **Historical:** ...` or `> **Design:** ...` near its top"]
    commit = state.group(1)
    if git("merge-base", "--is-ancestor", commit, "HEAD").returncode != 0:
        return [f"was verified against {commit}, which is not in the history of HEAD"]
    problems = references(page, text)
    after = releases_after(commit)
    if len(after) >= MAX_RELEASES:
        problems.append(f"was verified before {len(after)} releases ({', '.join(after)}): read it again, then --verify it")
    return problems


def verify(pages):
    if git("status", "--porcelain", "--", *(p for p in ("src", "userland", "libmyos", "boot"))).stdout:
        sys.exit("commit the changes in src, userland, libmyos and boot first: a page is verified against a commit")
    commit = git("rev-parse", "--short", "HEAD").stdout.strip()
    line = f"> **Verified against:** {git('describe', '--tags', '--match', 'v[0-9]*').stdout.strip() or commit} ({commit})"
    for page in pages:
        with open(page, encoding="utf-8", newline="") as f:
            text = f.read()
        top = "\n".join(text.splitlines()[:8])
        for old in (VERIFIED, HISTORICAL):
            if old.search(top):
                text = old.sub(lambda _: line, text, count=1)
                break
        else:
            title, _, rest = text.partition("\n")
            text = f"{title}\n\n{line}\n{rest}"
        with open(page, "w", encoding="utf-8", newline="") as f:
            f.write(text)
        print(f"{page}: {line[2:]}")


def main():
    if sys.argv[1:2] == ["--verify"] and sys.argv[2:]:
        verify(sys.argv[2:])
        return
    if sys.argv[1:]:
        sys.exit(__doc__)
    if git("rev-parse", "--is-shallow-repository").stdout.strip() == "true":
        sys.exit("needs the whole history: git fetch --unshallow --tags")
    if not git("tag", "--list", "v[0-9]*").stdout:
        sys.exit("needs the release tags: git fetch --tags")
    bad = 0
    pages = sorted(glob.glob(os.path.join(ROOT, "docs", "*.md")))
    for page in pages:
        for problem in check(page):
            bad += 1
            print(f"docs/{os.path.basename(page)} {problem}")
    if bad:
        sys.exit(f"DOCS CHECK FAILED: {bad} problems in {len(pages)} pages")
    print(f"DOCS CHECK PASSED: {len(pages)} pages")


if __name__ == "__main__":
    main()
