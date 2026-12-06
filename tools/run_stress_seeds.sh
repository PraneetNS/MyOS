#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."

SEEDS=20
OUTLOG="stresslogs/myos_stress_20seeds.log"
USE_RANDOM="${MYOS_STRESS_RANDOM:-0}"
REPRO_SEED="${MYOS_STRESS_SEED:-}"
POSITIONAL=()

while [ $# -gt 0 ]; do
    case "$1" in
        --random)
            USE_RANDOM=1
            shift
            ;;
        --repro|--seed)
            REPRO_SEED="${2:?missing seed argument}"
            shift 2
            ;;
        --help|-h)
            echo "Usage: $0 [N] [OUTLOG] [--random] [--repro <SEED>]"
            echo "  --random         Generate fresh cryptographic seeds per run and log them"
            echo "  --repro <SEED>   One-command reproducer: builds MYOS_STRESS=1 and runs exact SEED"
            exit 0
            ;;
        *)
            POSITIONAL+=("$1")
            shift
            ;;
    esac
done

if [ "${#POSITIONAL[@]}" -ge 1 ]; then SEEDS="${POSITIONAL[0]}"; fi
if [ "${#POSITIONAL[@]}" -ge 2 ]; then OUTLOG="${POSITIONAL[1]}"; fi

mkdir -p "$(dirname "$OUTLOG")" stresslogs

NEED_RESTORE=0
cleanup() {
    mdel -i disk.img ::/etc/stress_seed 2>/dev/null || true
    if [ "$NEED_RESTORE" -eq 1 ]; then
        make clean > /dev/null 2>&1 || true
        make -j"$(nproc)" > /dev/null 2>&1 || true
    fi
}
trap cleanup EXIT INT TERM

if [ -n "$REPRO_SEED" ]; then
    SEEDS=1
    OUTLOG="stresslogs/repro_${REPRO_SEED}.log"
    echo "[MYOS_STRESS] Clean-building kernel with MYOS_STRESS=1 for seed=$REPRO_SEED..."
    make clean > /dev/null 2>&1
    make MYOS_STRESS=1 -j"$(nproc)" > /dev/null 2>&1
    NEED_RESTORE=1
fi

: > "$OUTLOG"
SEEDS_FILE="$(dirname "$OUTLOG")/seeds_used.txt"
: > "$SEEDS_FILE"

echo "=== MYOS_STRESS=1 Campaign: N=$SEEDS seed(s) (Sessions 3, 10B, 16-21, 24, 25 + sysfuzz + /proc/stress) ===" | tee -a "$OUTLOG"

PASS_SEEDS=0
FAIL_SEEDS=0
T_START=$(date +%s)

for s in $(seq 1 "$SEEDS"); do
    if [ -n "$REPRO_SEED" ]; then
        SEED="$REPRO_SEED"
    elif [ "$USE_RANDOM" -eq 1 ]; then
        SEED=$(python3 -c 'import secrets; print(secrets.randbelow(0x7ffffffe) + 1)')
    else
        SEED=$((1000 + s))
    fi
    echo "$SEED" >> "$SEEDS_FILE"
    ST0=$(date +%s)

    # Inject /etc/stress_seed into disk.img so every VM in this seed boots with exact seed
    printf "%d\n" "$SEED" > /tmp/myos_stress_seed.txt
    mcopy -o -i disk.img /tmp/myos_stress_seed.txt ::/etc/stress_seed
    rm -f /tmp/myos_stress_seed.txt

    # 1. Run target sessions 3, 10B (concur_test + concur_suite), 16-21, 24, 25
    S_LOG="stresslogs/stress_seed_${SEED}_suite.log"
    if MYOS_SKIP_DISK_BUILD=1 MYOS_SESSIONS="3 10B 16 17 18 19 20 21 24 25" bash tools/test_boot.sh > "$S_LOG" 2>&1; then
        SUITE_OK=1
    else
        SUITE_OK=0
    fi

    # 2. Run sysfuzz (2000 iters) + read /proc/stress counters under this exact seed
    F_DISK="stresslogs/stress_seed_${SEED}_fuzz.img"
    F_LOG="stresslogs/stress_seed_${SEED}_fuzz.log"
    cp disk.img "$F_DISK"
    FUZZ_OK=0
    if python3 tools/vm_expect.py --disk "$F_DISK" --mem 256 --log "$F_LOG" --quiet --timeout 120 <<EOF
BOOT 45
CMD_T 90 sysfuzz.elf --iterations 2000 --seed $SEED
CMD cat /proc/stress
POWEROFF 15
EOF
    then
        tr -d '\r' < "$F_LOG" > "${F_LOG}.tmp" && mv "${F_LOG}.tmp" "$F_LOG"
        if grep -a -q "PASS: SYSFUZZ PASSED WITH ZERO CRASHES, LEAKS, OR ESCAPES" "$F_LOG" \
           && grep -a -q "lockdep_inversions: 0" "$F_LOG" \
           && grep -a -q "slept_cond_true: 0" "$F_LOG" \
           && grep -a -q "seed: $SEED" "$F_LOG"; then
            FUZZ_OK=1
        fi
    fi
    rm -f "$F_DISK"

    PREEMPT=$(grep -a "preempt_injections:" "$F_LOG" | tail -n 1 | awk '{print $2}' || echo "?")
    MIGHT=$(grep -a "might_sleep_checks:" "$F_LOG" | tail -n 1 | awk '{print $2}' || echo "?")
    LCHK=$(grep -a "lockdep_checks:" "$F_LOG" | tail -n 1 | awk '{print $2}' || echo "?")
    LINV=$(grep -a "lockdep_inversions:" "$F_LOG" | tail -n 1 | awk '{print $2}' || echo "?")
    SLEPT=$(grep -a "slept_cond_true:" "$F_LOG" | tail -n 1 | awk '{print $2}' || echo "?")
    SDUR=$(( $(date +%s) - ST0 ))

    if [ "$SUITE_OK" -eq 1 ] && [ "$FUZZ_OK" -eq 1 ]; then
        PASS_SEEDS=$((PASS_SEEDS + 1))
        echo "[SEED $s/$SEEDS seed=$SEED] PASS (${SDUR}s) | preempt=$PREEMPT might_sleep=$MIGHT lockdep_checks=$LCHK inversions=$LINV slept_cond_true=$SLEPT" | tee -a "$OUTLOG"
        if [ -z "$REPRO_SEED" ] && [ "$USE_RANDOM" -eq 0 ]; then
            rm -f "$S_LOG" "$F_LOG"
        fi
    else
        FAIL_SEEDS=$((FAIL_SEEDS + 1))
        echo "[SEED $s/$SEEDS seed=$SEED] FAIL (${SDUR}s) suite_ok=$SUITE_OK fuzz_ok=$FUZZ_OK | preempt=$PREEMPT inversions=$LINV slept_cond_true=$SLEPT" | tee -a "$OUTLOG"
        echo "  Reproduce with one command: ./tools/run_stress_seeds.sh --repro $SEED" | tee -a "$OUTLOG"
        echo "  Suite log saved at: $S_LOG ; Fuzz log saved at: $F_LOG" | tee -a "$OUTLOG"
        if [ "$SUITE_OK" -eq 0 ]; then
            grep -E "FAILED UNITS:|FAIL:|PANIC|MYOS_STRESS" "$S_LOG" | head -n 30 | tee -a "$OUTLOG"
        fi
        if [ "$FUZZ_OK" -eq 0 ]; then
            grep -E "FAIL:|PANIC|MYOS_STRESS|seed:|inversions|slept_cond" "$F_LOG" | head -n 30 | tee -a "$OUTLOG"
        fi
        break
    fi
done

TOT=$(( $(date +%s) - T_START ))
echo "=== MYOS_STRESS SUMMARY: $PASS_SEEDS/$SEEDS PASSED, $FAIL_SEEDS FAILED (total ${TOT}s) ===" | tee -a "$OUTLOG"
echo "Seeds logged in: $SEEDS_FILE (reproduce any seed: ./tools/run_stress_seeds.sh --repro <SEED>)" | tee -a "$OUTLOG"
[ "$FAIL_SEEDS" -eq 0 ]
