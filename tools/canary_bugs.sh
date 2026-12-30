#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_DIR"

cleanup() {
    touch src/pipe.c src/paging.c src/fat16.c src/agent.c src/futex.c src/fpu.c
    make -j"$(nproc)" > /dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

echo "==========================================================================================="
echo " MyOS Deliberate Canary Bug Suite (proving the regression suite detects broken kernels)"
echo "==========================================================================================="
printf "| %-32s | %-34s | %-12s | %-12s | %-8s |\n" "Canary Flag" "Injected Defect" "Session(s)" "Observed" "Result"
printf "|:---------------------------------|:-----------------------------------|:-------------|:-------------|:---------|\n"

# Format: CANARY_MACRO:human_description:MYOS_SESSIONS_target
CANARIES=(
    "MYOS_CANARY_PIPE_DROP:pipe_write drops final byte:1_4"
    "MYOS_CANARY_COW_NOCOPY:COW write fault skips frame copy:1_4"
    "MYOS_CANARY_FAT16_RENAME_NOFLUSH:fat16_rename skips disk flush:1_4"
    "MYOS_CANARY_CAP_ALLOW:agent_check_access returns allow:16"
    "MYOS_CANARY_FUTEX_LOST:futex_wake drops pending wakeups:24"
    "MYOS_CANARY_KILLSWITCH_TWICE:killswitch request handled twice:19"
    "MYOS_MUTATE_KILLSWITCH_NEW:a new agent runs during the stop:19"
    "MYOS_CANARY_XSAVE_SKIP_YMM:XSAVE omits YMM upper halves:xsave"
)

ALL_CAUGHT=1

for entry in "${CANARIES[@]}"; do
    IFS=":" read -r flag desc sess <<< "$entry"
    touch src/pipe.c src/paging.c src/fat16.c src/agent.c src/futex.c src/fpu.c
    make EXTRA_CFLAGS="-D${flag}=1" -j"$(nproc)" > /dev/null 2>&1

    LOG_FILE=$(mktemp)
    set +e
    if [[ "$sess" == xsave ]]; then
        bash tools/test_xsave.sh > "$LOG_FILE" 2>&1
    else
        MYOS_SKIP_DISK_BUILD=1 MYOS_SESSIONS="$sess" bash tools/test_boot.sh > "$LOG_FILE" 2>&1
    fi
    RC=$?
    set -e

    if [[ "$sess" == xsave ]] && ! grep -q 'XSAVE_FAIL thread AVX2 register checksum' "$LOG_FILE"; then
        STATUS="FAIL"
        OBS="WRONG RESULT"
        ALL_CAUGHT=0
        cat "$LOG_FILE"
    elif [ "$RC" -ne 0 ]; then
        STATUS="PASS"
        OBS="RED (rc=$RC)"
    else
        STATUS="FAIL"
        OBS="GREEN (missed!)"
        ALL_CAUGHT=0
    fi
    printf "| %-32s | %-34s | %-12s | %-12s | %-8s |\n" "$flag" "$desc" "S${sess}" "$OBS" "$STATUS"
    rm -f "$LOG_FILE"
done

echo ""
echo "MyFS, on the build machine:"
python3 tools/hwtest_myfs.py --bugs || ALL_CAUGHT=0

echo ""
if [ "$ALL_CAUGHT" -eq 1 ]; then
    echo "CANARY_BUGS_ALL_CAUGHT: All ${#CANARIES[@]} deliberate bugs caused the expected session(s) to fail."
    exit 0
else
    echo "CANARY_BUGS_MISSED: One or more deliberate bugs went undetected!"
    exit 1
fi
