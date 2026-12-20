#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos_flow_mutants.XXXXXX")
previous=src/flow.c
cleanup() {
    touch "$previous"
    make -j"$(nproc)" > "$work/restore.log" 2>&1 || { cat "$work/restore.log"; return 1; }
    rm -rf -- "$work"
}
trap cleanup EXIT
cp --sparse=always "${MYOS_DISK:-disk.img}" "$work/base.img"
mutants=(
    'FLOW_PIPE_READ:src/pipe.c:pipe'
    'FLOW_PIPE_WRITE:src/pipe.c:pipe'
    'FLOW_SOCKET_READ:src/socket.c:unix-socket'
    'FLOW_SOCKET_WRITE:src/socket.c:unix-socket'
    'FLOW_TMPFS_READ:src/tmpfs.c:tmpfs-reopen-read'
    'FLOW_MMAP:src/syscall.c:tmpfs-mmap'
    'FLOW_FORK:src/process.c:fork-exec-monotonic'
    'FLOW_LOOPBACK:src/net/netdev.c:loopback-provenance'
    'FLOW_NET:src/flow.c:secret-network-sink'
    'FLOW_FAT_READ:src/fat16.c:fat-read'
    'FLOW_FAT_WRITE:src/fat16.c:fat-write'
    'FLOW_EXECVE:src/flow.c:exec-taint'
    'FLOW_EXEC_MMAP:src/flow.c:exec-mmap'
    'FLOW_EXEC_MPROTECT:src/flow.c:exec-mprotect'
)
failed=0
for entry in "${mutants[@]}"; do
    IFS=: read -r mutant source row <<< "$entry"
    touch "$previous" "$source"
    previous=$source
    make MYOS_MUTATE="$mutant" -j"$(nproc)" > "$work/$mutant.build.log" 2>&1 || { cat "$work/$mutant.build.log"; exit 1; }
    if MYOS_DISK="$work/base.img" bash tools/test_flow.sh > "$work/$mutant.log" 2>&1; then
        echo "$mutant FAIL: all tests passed"
        failed=1
        continue
    fi
    actual=$(awk '/^FLOW_ROW_FAIL / { print $2 }' "$work/$mutant.log")
    pass_count=$(grep -c '^FLOW_ROW_PASS ' "$work/$mutant.log" || true)
    if [[ "$actual" == "$row" && "$pass_count" == 12 ]]; then
        echo "$mutant PASS: $actual (12 other rows passed)"
    else
        echo "$mutant FAIL: expected $row, got $actual ($pass_count other rows passed)"
        cat "$work/$mutant.log"
        failed=1
    fi
done
exit "$failed"
