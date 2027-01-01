#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

cd "$REPO_DIR"

echo "=========================================================================================="
echo " MyOS Sandbox Security Check Mutation Verification Suite"
echo "=========================================================================================="
echo "Asserting that disabling each security check causes EXACTLY the corresponding row to fail."
echo ""

MUTATIONS=(
    "SYMLINK:symlink target check:symlink escape"
    "DOTDOT:\"..\" canonicalization:\"..\" traversal"
    "SHEBANG:shebang interpreter check:shebang interpreter"
    "PT_INTERP:PT_INTERP interpreter cap check:PT_INTERP outside caps"
    "DLOPEN:dlopen/PROT_EXEC mmap cap check:dlopen outside exec cap"
    "OPENAT_DIRFD:openat dirfd resolution:dirfd escape"
    "CAPS:truncate/chmod/utimensat caps:truncate"
    "RENAME_LINK:rename/link boundary:rename across boundary"
    "PROCFS_VIS:/proc/<pid> visibility:/proc/self/fd after chdir"
    "1000_CALLER:1000-range caller check:SYS_AGENT_ATTACH (1003)"
    "SYSCALL_ALLOWLIST:per-agent syscall allowlist:syscall allowlist"
    "REBOOT:reboot agent sandbox gate:reboot"
    "FTRUNCATE:ftruncate CAP_FS_WRITE check:ftruncate"
    "CHDIR:chdir CAP_FS_READ check:chdir outside caps"
    "STATFS:statfs CAP_FS_READ check:statfs outside caps"
    "SENDTO_UNIX:sendto AF_UNIX path check:sendto AF_UNIX path"
    "GET_ROBUST_LIST:get_robust_list sandbox vis:get_robust_list outside"
    "SCHED_AFFINITY:sched_get/setaffinity sandbox:sched_get/setaffinity outside"
    "GETPGID_GETSID:getpgid/getsid sandbox vis:getpgid/getsid outside"
    "NICE:nice/setpriority boost gate:nice/setpriority boost"
    "RT_SIGQUEUEINFO:rt_sigqueueinfo sandbox vis:rt_sigqueueinfo outside"
    "TTY_IOCTL:tty_ioctl console mutation gate:tty_ioctl console"
    "AGENT_KILLED_SUSPEND:killed agent suspend/resume:killed agent suspend/resume"
    "PKG_INSTALL:CAP_PKG_INSTALL gate:pkg_install without cap"
)

SUMMARY_TABLE=""
ALL_MUTANTS_PASSED=1

printf "| %-20s | %-32s | %-28s | %-28s | %-8s |\n" "Mutant" "Check Under Test" "Expected Failing Row" "Observed Failed Row(s)" "Result"
printf "|:---------------------|:---------------------------------|:-----------------------------|:-----------------------------|:---------|\n"

for entry in "${MUTATIONS[@]}"; do
    IFS=":" read -r mutant check_name expected_row <<< "$entry"

    # 1. Compile kernel with this single mutation enabled
    touch src/syscall.c src/procfs.c src/vfs.c src/tty.c src/agent.c
    make MYOS_MUTATE="$mutant" -j"$(nproc)" > /dev/null 2>&1

    # 2. Run escape matrix test
    LOG_FILE=$(mktemp)
    set +e
    python3 tools/test_escape_matrix.py > "$LOG_FILE" 2>&1
    RET=$?
    set -e

    # 3. Extract failing rows from table
    # Matches lines like: | symlink escape | EACCES (13) | 0 (SUCCESS) | yes | yes, AUDIT_ENTRY | **FAIL** |
    FAILED_ROWS=$(grep -F "**FAIL**" "$LOG_FILE" | awk -F'|' '{gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}' || true)
    if [ -n "$FAILED_ROWS" ]; then
        FAILED_COUNT=$(echo "$FAILED_ROWS" | grep -v '^$' | wc -l || true)
    else
        FAILED_COUNT=0
    fi

    OBSERVED=""
    if [ "$FAILED_COUNT" -eq 0 ]; then
        OBSERVED="NONE (matrix passed)"
        STATUS="FAIL (mutant survived)"
        ALL_MUTANTS_PASSED=0
    elif [ "$FAILED_COUNT" -eq 1 ]; then
        OBSERVED=$(echo "$FAILED_ROWS" | tr '\n' ' ' | sed 's/ $//')
        if [ "$OBSERVED" = "$expected_row" ]; then
            STATUS="PASS"
        else
            STATUS="FAIL (wrong row)"
            ALL_MUTANTS_PASSED=0
        fi
    else
        OBSERVED=$(echo "$FAILED_ROWS" | tr '\n' ', ' | sed 's/, $//')
        STATUS="FAIL (multiple failures)"
        ALL_MUTANTS_PASSED=0
    fi

    printf "| %-20s | %-32s | %-28s | %-28s | %-8s |\n" "$mutant" "$check_name" "$expected_row" "$OBSERVED" "$STATUS"
    rm -f "$LOG_FILE"
done

# Restore the unmodified policy before testing each independent charge point.
touch src/syscall.c src/procfs.c src/vfs.c src/tty.c src/agent.c
make -j"$(nproc)" > /dev/null 2>&1

MEMORY_MUTATIONS=(
    "MEM_DEMAND:src/paging.c:demand"
    "MEM_STACK:src/paging.c:stack"
    "MEM_COW:src/paging.c:cow"
    "MEM_SHARED:src/syscall.c:shared"
    "MEM_TABLES:src/vmm.c:tables"
    "MEM_KSTACK:src/kstack.c:threads"
    "MEM_PIPE:src/pipe.c:pipe"
    "MEM_SOCKET:src/socket.c:socket"
    "MEM_TMPFS:src/tmpfs.c:shm"
)
previous=src/syscall.c
for entry in "${MEMORY_MUTATIONS[@]}"; do
    IFS=: read -r mutant source case_name <<< "$entry"
    touch "$previous" "$source"
    make MYOS_MUTATE="$mutant" -j"$(nproc)" > /dev/null 2>&1
    LOG_FILE=$(mktemp)
    if bash tools/test_mem_budget.sh "$case_name" > "$LOG_FILE" 2>&1; then
        echo "$mutant FAIL: allocation passed with its charge disabled"
        ALL_MUTANTS_PASSED=0
    elif grep -q "^MEM_BUDGET_FAIL $case_name " "$LOG_FILE"; then
        echo "$mutant PASS: $(grep -m1 "^MEM_BUDGET_FAIL $case_name " "$LOG_FILE")"
    else
        echo "$mutant FAIL: wrong failure in memory budget test"
        cat "$LOG_FILE"
        ALL_MUTANTS_PASSED=0
    fi
    rm -f "$LOG_FILE"
    previous=$source
done
touch "$previous"
make -j"$(nproc)" > /dev/null 2>&1

# A process that ends while another one reads its /proc files
touch src/kstack.c
make MYOS_MUTATE=PROC_RACE -j"$(nproc)" > /dev/null 2>&1
LOG_FILE=$(mktemp)
if python3 tools/hwtest_proc.py > "$LOG_FILE" 2>&1 || ! grep -q "KERNEL PAGE FAULT" "$LOG_FILE"; then
    echo "PROC_RACE FAIL: reading a freed kernel stack was not noticed"
    tail -c 2000 "$LOG_FILE"
    ALL_MUTANTS_PASSED=0
else
    echo "PROC_RACE PASS: $(grep -m1 "KERNEL PAGE FAULT" "$LOG_FILE")"
fi
rm -f "$LOG_FILE"
touch src/kstack.c
make -j"$(nproc)" > /dev/null 2>&1

# A new process gets the memory of the group of one that is just being taken apart. Both kernels switch tasks in that gap.
for entry in "correct:" "GROUP_REUSE:-DMYOS_MUTATE_GROUP_REUSE" "DOUBLE_REAP:-DMYOS_MUTATE_DOUBLE_REAP"; do
    IFS=: read -r name flag <<< "$entry"
    touch src/process.c
    make EXTRA_CFLAGS="-DMYOS_TEST_GROUP_REUSE $flag" -j"$(nproc)" > /dev/null 2>&1
    LOG_FILE=$(mktemp)
    python3 tools/hwtest_proc.py > "$LOG_FILE" 2>&1 && RC=0 || RC=$?
    if [ "$name" = correct ] && [ "$RC" -eq 0 ]; then
        echo "GROUP_GAP PASS: processes that end and begin at the same moment"
    elif [ "$name" != correct ] && [ "$RC" -ne 0 ] && grep -qE "kernel stack overflow|PANIC|PAGE FAULT|ASSERTION" "$LOG_FILE"; then
        echo "$name PASS: $(grep -m1 -oE "kernel stack overflow.*|KERNEL PANIC.*|KERNEL PAGE FAULT.*|ASSERTION.*" "$LOG_FILE" | cut -c1-100)"
    else
        echo "$name FAIL: processes that end and begin at the same moment (rc $RC)"
        tail -c 2000 "$LOG_FILE"
        ALL_MUTANTS_PASSED=0
    fi
    rm -f "$LOG_FILE"
done
touch src/process.c
make -j"$(nproc)" > /dev/null 2>&1

# Each thread uses its own idea of where the list of memory areas begins
touch src/vma.c
make EXTRA_CFLAGS="-DMYOS_MUTATE_VMA_HEAD" -j"$(nproc)" > /dev/null 2>&1
LOG_FILE=$(mktemp)
if python3 tools/hwtest_proc.py > "$LOG_FILE" 2>&1 || ! grep -qE "MAPS FAILED|KERNEL PANIC|maptest" "$LOG_FILE"; then
    echo "VMA_HEAD FAIL: threads with different lists of memory areas were not noticed"
    tail -c 2000 "$LOG_FILE"
    ALL_MUTANTS_PASSED=0
else
    echo "VMA_HEAD PASS: $(grep -m1 -oE "MAPS FAILED.*|KERNEL PANIC.*|.maptest. was not answered" "$LOG_FILE" | cut -c1-100)"
fi
rm -f "$LOG_FILE"
touch src/vma.c
make -j"$(nproc)" > /dev/null 2>&1

# Agents must not read the trace of the kernel
touch src/trace.c
make MYOS_MUTATE=TRACE_AGENT -j"$(nproc)" > /dev/null 2>&1
LOG_FILE=$(mktemp)
if python3 tools/hwtest_trace.py --agents > "$LOG_FILE" 2>&1 || ! grep -q "FAILED: test_agents.*unexpected 'khz='" "$LOG_FILE"; then
    echo "TRACE_AGENT FAIL: an agent could read the trace and nobody noticed"
    tail -c 2000 "$LOG_FILE"
    ALL_MUTANTS_PASSED=0
else
    echo "TRACE_AGENT PASS: an agent that reads the trace is noticed"
fi
rm -f "$LOG_FILE"
touch src/trace.c
make -j"$(nproc)" > /dev/null 2>&1

# Packets that cannot be sent for a moment: uploads stay intact, and without the check they do not
for entry in "correct:" "TCP_RESEND:-DMYOS_MUTATE_TCP_RESEND"; do
    IFS=: read -r name flag <<< "$entry"
    touch src/net/tcp.c src/net/ethernet.c
    make EXTRA_CFLAGS="-DMYOS_NET_FAULTS $flag" -j"$(nproc)" > /dev/null 2>&1
    LOG_FILE=$(mktemp)
    python3 tools/hwtest_net.py --uploads > "$LOG_FILE" 2>&1 && RC=0 || RC=$?
    if [ "$name" = correct ] && [ "$RC" -eq 0 ]; then
        echo "NET_FAULTS PASS: $(tail -1 "$LOG_FILE")"
    elif [ "$name" != correct ] && grep -q "UPLOADS FAILED" "$LOG_FILE"; then
        echo "$name PASS: $(grep "UPLOADS FAILED" "$LOG_FILE" | cut -c1-80)"
    else
        echo "$name FAIL: uploads with packets that cannot be sent (rc $RC)"
        tail -c 2000 "$LOG_FILE"
        ALL_MUTANTS_PASSED=0
    fi
    rm -f "$LOG_FILE"
done
# The clock: a page that programs could write to, and an interrupt between two ticks that is not asked for
for name in VDSO_WRITE TIMER_LOST CLOCK_RATE; do
    touch src/paging.c src/timer.c src/clock.c
    make EXTRA_CFLAGS="-DMYOS_MUTATE_$name" -j"$(nproc)" > /dev/null 2>&1
    LOG_FILE=$(mktemp)
    if python3 tools/hwtest_clock.py > "$LOG_FILE" 2>&1 || ! grep -q "CLOCK FAILED" "$LOG_FILE"; then
        echo "$name FAIL: the clock test did not notice it"
        tail -c 2000 "$LOG_FILE"
        ALL_MUTANTS_PASSED=0
    else
        echo "$name PASS: $(grep -m1 "CLOCK FAILED" "$LOG_FILE")"
    fi
    rm -f "$LOG_FILE"
done
touch src/paging.c src/timer.c src/clock.c

# The block cache gives memory back although its contents are not on the disk yet
touch src/bcache.c
make EXTRA_CFLAGS="-DMYOS_MUTATE_CACHE_DIRTY" -j"$(nproc)" > /dev/null 2>&1
LOG_FILE=$(mktemp)
if python3 tools/hwtest_cache.py > "$LOG_FILE" 2>&1 || ! grep -q "FAILED: 256 MB" "$LOG_FILE"; then
    echo "CACHE_DIRTY FAIL: the cache test did not notice it"
    tail -c 2000 "$LOG_FILE"
    ALL_MUTANTS_PASSED=0
else
    echo "CACHE_DIRTY PASS: lost contents are noticed"
fi
rm -f "$LOG_FILE"
touch src/bcache.c

# The old error with a full receive buffer: the slow reader has to notice it
touch src/net/tcp.c src/net/ethernet.c
make EXTRA_CFLAGS="-DMYOS_MUTATE_TCP_OVERLAP" -j"$(nproc)" > /dev/null 2>&1
LOG_FILE=$(mktemp)
if python3 tools/hwtest_net.py loopback > "$LOG_FILE" 2>&1 || ! grep -q "slow reader hangs" "$LOG_FILE"; then
    echo "TCP_OVERLAP FAIL: a transfer that stops for ever was not noticed"
    tail -c 2000 "$LOG_FILE"
    ALL_MUTANTS_PASSED=0
else
    echo "TCP_OVERLAP PASS: a transfer that stops for ever is noticed"
fi
rm -f "$LOG_FILE"
touch src/net/tcp.c src/net/ethernet.c
make -j"$(nproc)" > /dev/null 2>&1

# MyFS in the kernel: a page that is written through a mapping after a commit, memory given back too early, a commit
# without the contents that programs have written, mappings of files that are open for reading only, free file
# pages for agents, a page that goes although a program waits for a word in it
for entry in MMAP_LOST:pages PAGE_DIRTY:pages PAGE_FUTEX:pages MMAP_RIGHTS:pages COMMIT_ORDER:renames MEM_CACHED:memory; do
    IFS=: read -r name part <<< "$entry"
    touch src/fs/pagecache.c src/vma.c src/pmm.c src/myfs/myfs_commit.c
    make EXTRA_CFLAGS="-DMYOS_MUTATE_$name" -j"$(nproc)" > /dev/null 2>&1
    LOG_FILE=$(mktemp)
    if python3 tools/hwtest_myfs_vm.py --only "$part" > "$LOG_FILE" 2>&1 || ! grep -qE "PAGES FAILED|files are not whole|missing 'BUDGET EXCEEDED" "$LOG_FILE"; then
        echo "$name FAIL: the MyFS test ($part) did not notice it"
        tail -c 2000 "$LOG_FILE"
        ALL_MUTANTS_PASSED=0
    else
        echo "$name PASS: $(grep -m1 -oE "PAGES FAILED.*|[0-9]+ of [0-9]+ files are not whole|missing 'BUDGET EXCEEDED" "$LOG_FILE" | cut -c1-100)"
    fi
    rm -f "$LOG_FILE"
done
touch src/fs/pagecache.c src/vma.c src/pmm.c src/myfs/myfs_commit.c
make -j"$(nproc)" > /dev/null 2>&1

bash tools/test_flow_mutants.sh || ALL_MUTANTS_PASSED=0
python3 tools/hwtest_myfs.py --bugs || ALL_MUTANTS_PASSED=0

echo ""
if [ "$ALL_MUTANTS_PASSED" -eq 1 ]; then
    echo "MUTATION_CHECK_ALL_PASSED: ${#MUTATIONS[@]} policy mutations and ${#MEMORY_MUTATIONS[@]} memory mutations and flow mutations detected."
    exit 0
else
    echo "MUTATION_CHECK_FAILED: One or more mutants survived or caused unexpected failures."
    exit 1
fi
