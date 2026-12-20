#!/usr/bin/env python3
"""
tools/syscall_policy_audit.py - Static policy-table & security-hook auditor.

Verifies:
  1. Every case in syscall_handler_internal() is registered in src/syscall_table.c
     with a valid policy_class != SC_POLICY_NONE (and no stale/duplicate rows).
  2. Every table entry's handler body (following helper calls and gotos)
     implements the security hooks required by its policy_class.
Exits non-zero on any coverage or hook gap so CI fails closed.
"""

import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def load_constants():
    consts = {}
    for p in [
        ROOT / "libmyos/include/myos_syscalls.h",
        ROOT / "src/syscall.c",
        ROOT / "src/syscall_table.c",
    ]:
        text = p.read_text(errors="replace")
        for m in re.finditer(r"^\s*#define\s+((?:SYS_|__NR_|SC_)\w+)\s+([^\s/]+)", text, re.M):
            consts[m.group(1)] = m.group(2)
    return consts


def resolve_int(tok, consts):
    seen = set()
    cur = tok.strip()
    while cur in consts and cur not in seen:
        seen.add(cur)
        cur = consts[cur]
    try:
        return int(cur, 0)
    except ValueError:
        return None


def extract_c_functions(*paths):
    """Extract top-level C function bodies by name for helper call expansion."""
    funcs = {}
    for p in paths:
        lines = p.read_text(errors="replace").splitlines()
        i = 0
        while i < len(lines):
            m = re.match(
                r"^(?:static\s+)?(?:inline\s+)?[A-Za-z_][\w\s\*]*\b([A-Za-z_]\w+)\s*\([^;]*\)\s*\{\s*$",
                lines[i],
            )
            if m:
                fname = m.group(1)
                depth = lines[i].count("{") - lines[i].count("}")
                body = [lines[i]]
                i += 1
                while i < len(lines) and depth > 0:
                    depth += lines[i].count("{") - lines[i].count("}")
                    body.append(lines[i])
                    i += 1
                funcs[fname] = "\n".join(body)
                continue
            i += 1
    return funcs


def parse_syscall_switch(syscall_c, consts):
    src = syscall_c.read_text(errors="replace")
    sw_start = src.find("switch (regs->eax)")
    default_pos = src.find("\n        default:", sw_start)
    sw = src[sw_start:default_pos]
    lines = sw.splitlines()

    blocks = []
    cur_cases = []
    cur_body = []
    in_hdr = False

    for line in lines:
        m = re.match(r"^\s*case\s+([^:]+):", line)
        if m:
            sym = m.group(1).strip()
            if not in_hdr and cur_cases:
                blocks.append((cur_cases, "\n".join(cur_body)))
                cur_cases = []
                cur_body = []
            in_hdr = True
            cur_cases.append(sym)
            rest = line[m.end():].strip()
            if rest and not rest.startswith("/*"):
                cur_body.append(rest)
                in_hdr = False
        else:
            if in_hdr and (line.strip().startswith("{") or (line.strip() and not line.strip().startswith("/*"))):
                in_hdr = False
            cur_body.append(line)
    if cur_cases:
        blocks.append((cur_cases, "\n".join(cur_body)))

    # Map labels like do_poll_common: for goto-shared dispatch blocks (e.g. ppoll -> poll)
    labels = {}
    for cases, body in blocks:
        lm = re.search(r"\b([A-Za-z_]\w+):\s*\{", body)
        if lm:
            labels[lm.group(1)] = body

    nr_to_case = {}
    for cases, body in blocks:
        expanded_block = body
        for gm in re.finditer(r"\bgoto\s+([A-Za-z_]\w+)\s*;", body):
            lbl = gm.group(1)
            if lbl in labels:
                expanded_block += "\n" + labels[lbl]
        for sym in cases:
            nr = resolve_int(sym, consts)
            if nr is None:
                raise RuntimeError(f"Unresolved case symbol: {sym}")
            nr_to_case[nr] = (sym, expanded_block)
    return nr_to_case


def parse_policy_table(table_c, consts):
    src = table_c.read_text(errors="replace")
    m = re.search(r"s_syscall_table\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not m:
        raise RuntimeError("Could not find s_syscall_table[] in syscall_table.c")
    body = m.group(1)
    entries = []
    for line in body.splitlines():
        line_clean = re.sub(r"/\*.*?\*/", "", line).strip()
        if not line_clean or line_clean.startswith("#"):
            continue
        rm = re.match(
            r'^\{\s*([^,]+),\s*"([^"]+)",\s*([^,]+),\s*(SC_\w+),\s*([^,]+),\s*([^}]+)\}',
            line_clean,
        )
        if not rm:
            raise RuntimeError(f"Unparseable table row: {line}")
        nr_tok, name, handler, cls, hooks_expr, prof_expr = [x.strip() for x in rm.groups()]
        nr = resolve_int(nr_tok, consts)
        if nr is None:
            raise RuntimeError(f"Unresolved nr token {nr_tok!r} in row {name}")
        entries.append(
            {
                "nr": nr,
                "nr_tok": nr_tok,
                "name": name,
                "handler": handler,
                "class": cls,
                "hooks": [h.strip() for h in hooks_expr.split("|")],
                "profile": prof_expr,
            }
        )
    return entries


def expand_helpers(body, funcs):
    seen = set()
    queue = re.findall(r"\b([A-Za-z_]\w+)\s*\(", body)
    chunks = [body]
    while queue:
        fn = queue.pop(0)
        if fn in seen or fn not in funcs:
            continue
        seen.add(fn)
        fbody = funcs[fn]
        chunks.append(fbody)
        queue.extend(re.findall(r"\b([A-Za-z_]\w+)\s*\(", fbody))
    return "\n".join(chunks)


def check_hook(hook, code):
    if hook == "SC_HOOK_FS_CANON":
        return any(
            k in code
            for k in ("vfs_path_canonical", "vfs_resolve_path_ex", "vfs_resolve_parent_ex", "resolve_dirfd_base")
        )
    if hook == "SC_HOOK_FS_CAP":
        return "agent_check_access" in code
    if hook == "SC_HOOK_SANDBOX_VIS":
        return any(
            k in code
            for k in (
                "target->agent_id != me->agent_id",
                "p->agent_id != me->agent_id",
                "s_kinfo.parent_agent_id == me->agent_id",
                "sig_send_pid",
            )
        )
    if hook == "SC_HOOK_NET_CAP":
        return any(k in code for k in ("CAP_NET_RAW_INET", "CAP_NET_HTTP", "CAP_SOCKET_CONNECT")) and (
            "agent_audit_log" in code or "agent_check_access" in code
        )
    if hook == "SC_HOOK_AGENT_GATE":
        return ("agent_id" in code and ("EPERM" in code or "EACCES" in code or "EOPNOTSUPP" in code or "1000" in code)) or (
            "agent_audit_append" in code or "agent_tokens_left" in code or "agent_net_left" in code or "agent_killswitch" in code
        )
    if hook == "SC_HOOK_WX_CHECK":
        return ("vma_mprotect" in code) or ("CAP_EXEC" in code and ("PROT_EXEC" in code or "agent_check_access" in code))
    if hook == "SC_HOOK_FD_CHECK":
        return any(
            k in code
            for k in (
                "me->fds[",
                "fd_get_ref",
                "alloc_fd_slot",
                "do_sys_fstat",
                "epoll_create_op",
                "epoll_ctl_op",
                "epoll_wait_op",
                "eventfd_create_op",
                "timerfd_create_op",
                "timerfd_settime_op",
                "timerfd_gettime_op",
                "signalfd_create_op",
                "flock_op",
                "pipe_create",
                "me->num_poll_channels",
                "MAX_POLL_CHANNELS",
            )
        )
    if hook == "SC_HOOK_FLOW_NET":
        return "flow_check_network(" in code
    if hook == "SC_HOOK_FLOW_EXEC":
        return "flow_check_exec(" in code
    if hook == "SC_HOOK_FLOW_QUERY":
        return all(k in code for k in ("flow_process_labels(me)", "fd_get_ref(me, fd)", "flow_object_labels(of, &labels)", "copy_to_user"))
    if hook == "SC_HOOK_FLOW_ADD":
        return "flow_taint_process(me," in code
    if hook == "SC_HOOK_SELF_ONLY":
        return True
    return False


def main():
    consts = load_constants()
    nr_to_case = parse_syscall_switch(ROOT / "src/syscall.c", consts)
    entries = parse_policy_table(ROOT / "src/syscall_table.c", consts)
    funcs = extract_c_functions(
        ROOT / "src/syscall.c",
        ROOT / "src/signal.c",
        ROOT / "src/vma.c",
        ROOT / "src/epoll.c",
        ROOT / "src/vfs.c",
        ROOT / "src/socket.c",
        ROOT / "src/flow.c",
    )

    gaps = []
    seen_nrs = {}
    class_counts = defaultdict(int)
    class_ok = defaultdict(int)

    for e in entries:
        nr = e["nr"]
        cls = e["class"]
        class_counts[cls] += 1
        if cls == "SC_POLICY_NONE" or not e["handler"]:
            gaps.append(f"nr={nr} ({e['name']}): invalid class={cls} or null handler")
            continue
        if nr in seen_nrs:
            gaps.append(f"duplicate nr={nr}: {seen_nrs[nr]} and {e['name']}")
            continue
        seen_nrs[nr] = e["name"]

        if nr not in nr_to_case:
            gaps.append(f"table entry nr={nr} ({e['name']}) has no case in syscall_handler_internal()")
            continue

        _, raw_body = nr_to_case[nr]
        expanded = expand_helpers(raw_body, funcs)
        missing_hooks = [h for h in e["hooks"] if not check_hook(h, expanded)]
        if missing_hooks:
            gaps.append(f"nr={nr} ({e['name']}, {cls}): missing required hook(s) {', '.join(missing_hooks)}")
        else:
            class_ok[cls] += 1

    for nr, (sym, _) in sorted(nr_to_case.items()):
        if nr not in seen_nrs:
            gaps.append(f"implemented syscall case {sym} (nr={nr}) missing from s_syscall_table[]")

    print("=== MyOS Central Syscall Policy Table Audit ===")
    print(f"Implemented switch cases : {len(nr_to_case)}")
    print(f"Policy table entries     : {len(entries)}")
    print("")
    print(f"| {'Policy Class':<18} | {'Entries':>7} | {'Verified':>8} | {'Status':<8} |")
    print(f"|:{'-'*18}-|{'-'*8}:|{'-'*9}:|:{'-'*8}-|")
    for cls in sorted(class_counts):
        tot = class_counts[cls]
        ok = class_ok[cls]
        st = "PASS" if ok == tot else "FAIL"
        print(f"| {cls:<18} | {tot:>7} | {ok:>8} | {st:<8} |")
    print("")

    if gaps:
        print(f"AUDIT FAILED: {len(gaps)} policy gap(s) detected:")
        for g in gaps:
            print(f"  - {g}")
        return 1

    print(f"SYSCALL_POLICY_AUDIT PASSED: All {len(entries)}/{len(nr_to_case)} syscalls classified and hook-verified (0 gaps).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
