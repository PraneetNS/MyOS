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

# Restore clean build
touch src/syscall.c src/procfs.c src/vfs.c src/tty.c src/agent.c
make -j"$(nproc)" > /dev/null 2>&1

echo ""
if [ "$ALL_MUTANTS_PASSED" -eq 1 ]; then
    echo "MUTATION_CHECK_ALL_PASSED: All ${#MUTATIONS[@]} mutants killed by exactly their corresponding matrix rows."
    exit 0
else
    echo "MUTATION_CHECK_FAILED: One or more mutants survived or caused unexpected failures."
    exit 1
fi
