#!/bin/bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
cd "$(dirname "$0")/.."

SUITE_T0=$(date +%s)
TMPBASE="${MYOS_TMPDIR:-/var/tmp}"
[ -d "$TMPBASE" ] && [ -w "$TMPBASE" ] || TMPBASE="/tmp"
WORKDIR=$(mktemp -d "${TMPBASE}/myos_suite.XXXXXX")
PIDS_TO_KILL=()
# Logs of failed sessions stay here, also when the suite is stopped before its summary
FAILED_LOGS="$TMPBASE/myos_failed/$(date +%Y%m%d-%H%M%S)-$$"

cleanup() {
    for p in "${PIDS_TO_KILL[@]:-}"; do
        kill -9 "$p" 2>/dev/null || true
    done
    rm -rf "$WORKDIR"
}
trap cleanup EXIT INT TERM

FSCK_CMD="fsck.fat"
if [ -x "$HOME/.local/bin/fsck.fat" ]; then
    FSCK_CMD="$HOME/.local/bin/fsck.fat"
fi

if [ "${MYOS_SKIP_DISK_BUILD:-0}" != "1" ]; then
    echo "[TEST] Rebuilding disk image..."
    bash tools/build_disk.sh
fi

if [ ! -f disk.img ]; then
    echo "FAIL: disk.img missing"
    exit 1
fi

# Create one sparse local base copy so parallel workers do fast local sparse clones (avoids repeated 4GB reads over WSL drvfs).
BASE_DISK="$WORKDIR/base_disk.img"
cp --sparse=always disk.img "$BASE_DISK"

mk_disk() {
    local dst="$WORKDIR/disk_${1}.img"
    cp --sparse=always "$BASE_DISK" "$dst"
    echo "$dst"
}

disk_contains() {
    python3 -c '
import os, sys, errno
needle = sys.argv[1].encode("utf-8")
path = sys.argv[2]
fd = os.open(path, os.O_RDONLY)
try:
    size = os.fstat(fd).st_size
    off = 0
    chunk = 4 * 1024 * 1024
    overlap = max(len(needle) - 1, 0)
    prev = b""
    while off < size:
        try:
            data_off = os.lseek(fd, off, os.SEEK_DATA)
        except OSError as e:
            if e.errno == errno.ENXIO:
                break
            data_off = off
        if data_off > off:
            prev = b""
            off = data_off
        try:
            hole_off = os.lseek(fd, off, os.SEEK_HOLE)
        except OSError:
            hole_off = size
        os.lseek(fd, off, os.SEEK_SET)
        rem = hole_off - off
        while rem > 0:
            buf = os.read(fd, min(chunk, rem))
            if not buf:
                rem = 0
                break
            if needle in (prev + buf):
                sys.exit(0)
            prev = buf[-overlap:] if overlap else b""
            off += len(buf)
            rem -= len(buf)
        off = hole_off
finally:
    os.close(fd)
sys.exit(1)
' "$1" "$2"
}

record_pass() {
    local num="$1"
    local title="$2"
    local dur="$3"
    echo "Session $num | $title | PASS (${dur}s)" > "$WORKDIR/status_${num}.txt"
    echo "[PASS] Session $num: $title (${dur}s)"
}

record_fail() {
    local num="$1"
    local title="$2"
    echo "Session $num | $title | FAIL" > "$WORKDIR/status_${num}.txt"
    echo "[FAIL] Session $num: $title"
}

# =============================================================================
# Session 1 -> 2 -> 3 -> 4 (shared disk persistence chain)
# =============================================================================
run_session_1_4() {
    local DISK
    DISK=$(mk_disk "s1_4")

    # --- Session 1 ---
    local T0=$(date +%s)
    local LOG1="$WORKDIR/s1.log"
    echo "[TEST] Session 1: Booting and testing commands, VFS, utilities, and regressions..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG1" --quiet --timeout 180 <<'EOF'
BOOT 60
CMD help
CMD pwd
CMD mkdir /tmp
CMD cd /tmp
CMD pwd
CMD touch myfile.txt
CMD ls
CMD cp myfile.txt copied.txt
CMD mv copied.txt renamed.txt
CMD rm myfile.txt
CMD ls -l
CMD cd /
CMD cat /large.txt
CMD_T 60 fstest
CMD_T 180 lfntest
CMD hello.elf
CMD argtest hello world 123
CMD forktest.elf
CMD forkexec.elf
CMD heaptest.elf
CMD badwrite.elf
CMD fbtest.elf
CMD ttytest
CMD sigtest
CMD jobtest
CMD shmtest.elf
CMD sockettest.elf
CMD ptytest.elf
CMD_T 90 ipctest.elf
CMD_T 180 memtest
EXIT_RESPAWN 30
POWEROFF 20
EOF
    tr -d '\r' < "$LOG1" > "${LOG1}.tmp" && mv "${LOG1}.tmp" "$LOG1"

    grep -q "BOOT OK" "$LOG1" || { echo "FAIL: S1 'BOOT OK' not found"; cat "$LOG1"; return 1; }
    grep -q "\[fb\] 1024x768x32" "$LOG1" || { echo "FAIL: S1 Framebuffer boot log not found"; return 1; }
    grep -q "\[mouse\] PS/2 mouse ready" "$LOG1" || { echo "FAIL: S1 PS/2 mouse init log not found"; return 1; }
    grep -q "MyOS Userland Shell (sh)" "$LOG1" || { echo "FAIL: S1 Shell welcome not found"; return 1; }
    grep -q "sh:/tmp" "$LOG1" || { echo "FAIL: S1 Prompt did not reflect cwd /tmp"; return 1; }
    grep -i -q "renamed.txt" "$LOG1" || { echo "FAIL: S1 renamed.txt not found"; return 1; }
    grep -q "LARGE_FILE_START_" "$LOG1" || { echo "FAIL: S1 LARGE_FILE_START_ not found"; return 1; }
    grep -q "_LARGE_FILE_END" "$LOG1" || { echo "FAIL: S1 _LARGE_FILE_END not found"; return 1; }
    for m in "ENOENT verified" "EEXIST verified" "ENOTEMPTY verified" "bad pointer EFAULT verified" \
             "read past EOF verified" "multi-cluster write and read verified" "nested dirs verified" \
             "ALL FSTESTS COMPLETED"; do
        grep -q "\[fstest\] $m" "$LOG1" || { echo "FAIL: S1 fstest missing '$m'"; return 1; }
    done
    for m in "PASS: 30-file alias collision" "PASS: Directory growth across clusters" \
             "PASS: 255-character filename succeeded" "PASS: 256-character filename rejected with -ENAMETOOLONG" \
             "PASS: UTF-8 filenames" "PASS: Legal-in-LFN characters" "PASS: Leading dot (.hidden) verified" \
             "PASS: Trailing dot and space filenames rejected" "PASS: Case collision" \
             "PASS: short <-> long rename verified" "PASS: Case-only rename verified" \
             "PASS: Cross-directory and same-directory file replacement verified" \
             "PASS: Directory cross-directory rename with '..' fix and clean entries verified" \
             "PASS: Zero frame leaks across LFN process lifecycle" \
             "ALL LFN TESTS PASSED SUCCESSFULLY!"; do
        grep -q "\[lfntest\] $m" "$LOG1" || { echo "FAIL: S1 lfntest missing '$m'"; return 1; }
    done
    grep -q "Hello from a REAL ELF binary" "$LOG1" || { echo "FAIL: S1 hello.elf"; return 1; }
    grep -q "argc = 4" "$LOG1" && grep -q "argv\[3\] = '123'" "$LOG1" && grep -q "argtest done" "$LOG1" || { echo "FAIL: S1 argtest"; return 1; }
    grep -q "\[forktest\] I am the PARENT" "$LOG1" && grep -q "\[forktest\] I am the CHILD" "$LOG1" || { echo "FAIL: S1 forktest"; return 1; }
    grep -q "\[forkexec\] parent: child finished" "$LOG1" || { echo "FAIL: S1 forkexec"; return 1; }
    grep -q "Hello from the heap!" "$LOG1" && grep -q "\[heaptest\] done, exiting" "$LOG1" || { echo "FAIL: S1 heaptest"; return 1; }
    grep -q "PAGE FAULT" "$LOG1" || { echo "FAIL: S1 badwrite"; return 1; }
    grep -q "\[fbtest\] PASS" "$LOG1" || { echo "FAIL: S1 fbtest"; return 1; }
    grep -q "TTYTEST_PASSED" "$LOG1" || { echo "FAIL: S1 ttytest"; return 1; }
    grep -q "=== ALL SIGTESTS PASSED ===" "$LOG1" || { echo "FAIL: S1 sigtest"; return 1; }
    grep -q "=== ALL JOBTESTS PASSED ===" "$LOG1" || { echo "FAIL: S1 jobtest"; return 1; }
    grep -q "ALL STAGE 18B STEP 2 TESTS PASSED" "$LOG1" || { echo "FAIL: S1 shmtest"; return 1; }
    grep -q "ALL STAGE 18B STEP 3 SOCKET TESTS PASSED SUCCESSFULLY" "$LOG1" || { echo "FAIL: S1 sockettest"; return 1; }
    grep -q "ALL STAGE 18B STEP 4 PTY TESTS PASSED SUCCESSFULLY" "$LOG1" || { echo "FAIL: S1 ptytest"; return 1; }
    grep -q "ALL STAGE 18B IPC & SESSION TESTS PASSED (5/5)" "$LOG1" || { echo "FAIL: S1 ipctest"; return 1; }
    grep -q "Total RAM: 255 MB" "$LOG1" || { echo "FAIL: S1 Total RAM"; return 1; }
    grep -q "Kernel heap self-test passed" "$LOG1" || { echo "FAIL: S1 kheap self-test"; return 1; }
    for m in "COW correctness" "COW efficiency" "Demand paging" "Stack auto-growth" "Stack guard gap" \
             "mmap / munmap" "Protection violations" "Fork storm" "\[memtest\] ALL TESTS PASSED SUCCESSFULLY!"; do
        grep -q "$m" "$LOG1" || { echo "FAIL: S1 memtest missing '$m'"; return 1; }
    done
    grep -q "respawning sh.elf" "$LOG1" || { echo "FAIL: S1 PID 1 respawn"; return 1; }
    record_pass "1" "Booting and testing commands, VFS, utilities, and regressions" "$(( $(date +%s) - T0 ))"

    # --- Session 2 ---
    T0=$(date +%s)
    local LOG2="$WORKDIR/s2.log"
    echo "[TEST] Session 2: Persistence test across QEMU reboot with the SAME disk.img..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG2" --quiet <<'EOF'
BOOT 45
CMD cat /persist.txt
CMD cat /nest1/nest2/test.txt
POWEROFF 15
EOF
    tr -d '\r' < "$LOG2" > "${LOG2}.tmp" && mv "${LOG2}.tmp" "$LOG2"
    grep -q "PERSISTENCE_TEST_OK" "$LOG2" || { echo "FAIL: S2 PERSISTENCE_TEST_OK missing"; cat "$LOG2"; return 1; }
    grep -q "nested_ok" "$LOG2" || { echo "FAIL: S2 nested_ok missing"; cat "$LOG2"; return 1; }
    record_pass "2" "Persistence test across QEMU reboot with the SAME disk.img" "$(( $(date +%s) - T0 ))"

    # --- Session 3 ---
    run_session_3_on_disk "$DISK" || return 1

    # --- Session 4 ---
    T0=$(date +%s)
    echo "[TEST] Session 4: Host-side FAT filesystem integrity check..."
    "$FSCK_CMD" -n "$DISK" || { echo "FAIL: S4 fsck.fat failed"; return 1; }
    mdir -i "$DISK" :: > /dev/null
    mtype -i "$DISK" ::/persist.txt | grep -q "PERSISTENCE_TEST_OK" || { echo "FAIL: S4 persist.txt"; return 1; }
    mtype -i "$DISK" ::/tmp/a | grep -q "hello" || { echo "FAIL: S4 /tmp/a"; return 1; }
    mtype -i "$DISK" ::/tmp/b | grep -q "hello" || { echo "FAIL: S4 /tmp/b"; return 1; }
    record_pass "4" "Host-side FAT filesystem integrity check" "$(( $(date +%s) - T0 ))"
}

run_session_3_on_disk() {
    local DISK="$1"
    local T0=$(date +%s)
    local LOG3="$WORKDIR/s3.log"
    echo "[TEST] Session 3: Stage 14 IPC, pipes, redirections, pipelines, filters, and stress test..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG3" --quiet --timeout 90 <<'EOF'
BOOT 45
CMD echo hello > /tmp/a
CMD cat /tmp/a
CMD echo one >> /tmp/a
CMD cat /tmp/a
CMD cat /tmp/a | wc -l
CMD yes | head -n 5
CMD ls /bin | grep elf | sort | head -n 4
CMD cat < /tmp/a | tee /tmp/b | wc -c
CMD diff /tmp/a /tmp/b
CMD false; echo $?
CMD true; echo $?
CMD ls /nonexistent 2> /tmp/err
CMD cat /tmp/err
CMD cat /big.txt | wc -c
CMD_T 90 stress
POWEROFF 15
EOF
    tr -d '\r' < "$LOG3" > "${LOG3}.tmp" && mv "${LOG3}.tmp" "$LOG3"
    grep -q "hello" "$LOG3" || { echo "FAIL: S3 echo hello"; cat "$LOG3"; return 1; }
    grep -q "one" "$LOG3" || { echo "FAIL: S3 echo one"; return 1; }
    grep -q "2" "$LOG3" || { echo "FAIL: S3 wc -l"; return 1; }
    grep -q "y" "$LOG3" || { echo "FAIL: S3 yes | head"; return 1; }
    grep -E -q "(agentctl.elf|argtest.elf)" "$LOG3" || { echo "FAIL: S3 multi-stage pipe"; return 1; }
    grep -q "10" "$LOG3" && grep -q "Files /tmp/a and /tmp/b match" "$LOG3" || { echo "FAIL: S3 tee/diff"; return 1; }
    grep -q "ls: cannot access '/nonexistent'" "$LOG3" || { echo "FAIL: S3 stderr redir"; return 1; }
    grep -q "70000" "$LOG3" || { echo "FAIL: S3 70KB pipe"; return 1; }
    grep -q "ALL 50 ITERATIONS PASSED - NO LEAKS!" "$LOG3" || { echo "FAIL: S3 stress"; cat "$LOG3"; return 1; }
    record_pass "3" "Stage 14 IPC, pipes, redirections, pipelines, filters, and stress test" "$(( $(date +%s) - T0 ))"
}

run_session_3() {
    local DISK
    DISK=$(mk_disk "s3")
    run_session_3_on_disk "$DISK"
}

run_session_5() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s5")
    local LOG="$WORKDIR/s5.log"
    echo "[TEST] Session 5: Low-memory boot test (-m 64)..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --log "$LOG" --quiet <<'EOF'
BOOT 45
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "BOOT OK" "$LOG" || { echo "FAIL: S5 BOOT OK"; cat "$LOG"; return 1; }
    grep -q "Total RAM: 63 MB" "$LOG" || { echo "FAIL: S5 Total RAM 63MB"; return 1; }
    grep -q "Kernel heap self-test passed" "$LOG" || { echo "FAIL: S5 kheap self-test"; return 1; }
    record_pass "5" "Low-memory boot test (-m 64)" "$(( $(date +%s) - T0 ))"
}

run_session_6() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s6")
    local LOG="$WORKDIR/s6.log"
    echo "[TEST] Session 6: Live job control and interactive TTY signals over COM1..."
    local rc=0
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF' || rc=$?
BOOT 45
CMD echo echo warm | sh.elf
CMD shinfo
SEND_LINE spin.elf
WAIT 30 /bin/spin.elf
SEND_CTRL c
WAIT_PROMPT 30
CMD echo exit_case1=$?
SEND_LINE spin.elf
WAIT 30 /bin/spin.elf
SEND_CTRL \
WAIT_PROMPT 30
CMD echo exit_case6=$?
SEND_LINE spin.elf
WAIT 30 /bin/spin.elf
SEND_CTRL z
WAIT_PROMPT 30
CMD jobs
SEND_LINE fg
WAIT 30 resumed by SIGCONT
SEND_CTRL c
WAIT_PROMPT 30
CMD echo exit_case2=$?
CMD spin.elf &
CMD jobs
CMD kill %1
CMD wait %1
CMD jobs
SEND_LINE spin.elf
WAIT 30 /bin/spin.elf
SEND_CTRL z
WAIT_PROMPT 30
CMD bg
CMD jobs
CMD kill %1
CMD wait %1
CMD jobs
SEND_LINE cat | spin.elf
WAIT 30 /bin/spin.elf
SEND_CTRL c
WAIT_PROMPT 30
CMD echo exit_case5=$?
SEND_LINE cat &
WAIT 30 stopped by signal 21
SEND_ENTER
WAIT_PROMPT 30
CMD jobs
CMD kill %1
CMD wait %1
CMD jobs
CMD echo echo subshell_works | sh.elf
CMD shinfo
POWEROFF 30
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" 2>/dev/null && mv "${LOG}.tmp" "$LOG" || true
    if [ "$rc" -ne 0 ]; then
        echo "FAIL: S6 vm_expect ($rc)"
        tail -n 60 "$LOG" 2>/dev/null || true
        return 1
    fi

    grep -q "exit_case1=130" "$LOG" || { echo "FAIL: S6 Case 1"; cat "$LOG"; return 1; }
    grep -q "exit_case6=131" "$LOG" || { echo "FAIL: S6 Case 6"; cat "$LOG"; return 1; }
    grep -q "\[1\]+ Stopped  spin.elf" "$LOG" || { echo "FAIL: S6 Case 2 stopped"; cat "$LOG"; return 1; }
    grep -q "\[1\] + Stopped  spin.elf" "$LOG" || { echo "FAIL: S6 Case 2 jobs"; cat "$LOG"; return 1; }
    grep -q "PID [0-9]* resumed by SIGCONT" "$LOG" || { echo "FAIL: S6 Case 2 SIGCONT"; cat "$LOG"; return 1; }
    grep -q "exit_case2=130" "$LOG" || { echo "FAIL: S6 Case 2 exit"; cat "$LOG"; return 1; }
    grep -q "\[1\]   Running  spin.elf" "$LOG" || { echo "FAIL: S6 Case 3 running"; cat "$LOG"; return 1; }
    grep -q "\[1\]+ Terminated  spin.elf" "$LOG" || { echo "FAIL: S6 Case 3 terminated"; cat "$LOG"; return 1; }
    grep -q "\[1\]+ spin.elf &" "$LOG" || { echo "FAIL: S6 Case 4 bg"; cat "$LOG"; return 1; }
    grep -q "exit_case5=130" "$LOG" || { echo "FAIL: S6 Case 5 pipeline"; return 1; }
    grep -q "PID [0-9]* (cat) stopped by signal 21" "$LOG" || { echo "FAIL: S6 Case 7 SIGTTIN"; return 1; }
    grep -q "\[1\] + Stopped  cat" "$LOG" || { echo "FAIL: S6 Case 7 jobs"; return 1; }
    grep -q "subshell_works" "$LOG" || { echo "FAIL: S6 subshell"; return 1; }
    local BASELINE FINAL DIFF
    BASELINE=$(grep "sh: pid=" "$LOG" | head -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    FINAL=$(grep "sh: pid=" "$LOG" | tail -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    if [ -z "$BASELINE" ] || [ -z "$FINAL" ]; then
        echo "FAIL: S6 Case 8 could not parse shinfo"; cat "$LOG"; return 1
    fi
    DIFF=$((BASELINE - FINAL))
    if [ "$DIFF" -lt -8 ] || [ "$DIFF" -gt 8 ]; then
        echo "FAIL: S6 Case 8 frame leak: baseline $BASELINE vs final $FINAL (diff $DIFF)"; cat "$LOG"; return 1
    fi
    record_pass "6" "Live job control and interactive TTY signals over COM1" "$(( $(date +%s) - T0 ))"
}

run_session_7() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s7")
    local LOG="$WORKDIR/s7.log"
    echo "[TEST] Session 7: Stage 16 Time, RTC, sleeping wait queue, procfs, scheduler, and responsiveness..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD true
CMD shinfo
CMD date
CMD date -u
CMD_T 30 timetest.elf
CMD_T 30 sigtest.elf
CMD_T 30 fputest.elf
CMD uptime
CMD free
CMD cat /proc/uptime
CMD cat /proc/meminfo
CMD cat /proc/self/cmdline
CMD spin.elf &
CMD ps
CMD kill %1
CMD jobs
CMD spin.elf &
CMD spin.elf &
CMD echo responsive_under_two_spinners
CMD kill %1
CMD kill %2
CMD kill %3
CMD jobs
CMD echo time_write > /tmp/timed.txt
CMD ls -l /tmp
CMD shinfo
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"

    local DATE_LOCAL DATE_UTC YEAR LH LM UH UM L_MIN U_MIN DIFF_MIN
    DATE_LOCAL=$(grep -E "(IST|LOC) [0-9]{4}" "$LOG" | head -n 1 || true)
    DATE_UTC=$(grep -E "UTC [0-9]{4}" "$LOG" | head -n 1 || true)
    [ -n "$DATE_LOCAL" ] && [ -n "$DATE_UTC" ] || { echo "FAIL: S7 date missing"; cat "$LOG"; return 1; }
    YEAR=$(echo "$DATE_LOCAL" | grep -oE "[0-9]{4}$")
    [ "$YEAR" -ge 2026 ] || { echo "FAIL: S7 year $YEAR < 2026"; return 1; }
    LH=$(echo "$DATE_LOCAL" | grep -oE "[0-9]{2}:[0-9]{2}:[0-9]{2}" | head -n 1 | cut -d: -f1)
    LM=$(echo "$DATE_LOCAL" | grep -oE "[0-9]{2}:[0-9]{2}:[0-9]{2}" | head -n 1 | cut -d: -f2)
    UH=$(echo "$DATE_UTC" | grep -oE "[0-9]{2}:[0-9]{2}:[0-9]{2}" | head -n 1 | cut -d: -f1)
    UM=$(echo "$DATE_UTC" | grep -oE "[0-9]{2}:[0-9]{2}:[0-9]{2}" | head -n 1 | cut -d: -f2)
    L_MIN=$(( 10#$LH * 60 + 10#$LM ))
    U_MIN=$(( 10#$UH * 60 + 10#$UM ))
    DIFF_MIN=$(( (L_MIN - U_MIN + 1440) % 1440 ))
    [ "$DIFF_MIN" -ge 329 ] && [ "$DIFF_MIN" -le 331 ] || { echo "FAIL: S7 tz diff $DIFF_MIN"; return 1; }

    grep -q "\[timetest\] sleeper cpu_ticks=[0-4] (< 5) PASS" "$LOG" || { echo "FAIL: S7 sleeper ticks"; return 1; }
    grep -q "\[timetest\] sleep 2 elapsed ticks=.* (190-230) PASS" "$LOG" || { echo "FAIL: S7 sleep 2"; return 1; }
    grep -q "\[timetest\] meminfo FramesFree=.* vs sys_free_frames=.* MATCH PASS" "$LOG" || { echo "FAIL: S7 meminfo match"; return 1; }
    grep -q "=== ALL TIMETESTS PASSED ===" "$LOG" || { echo "FAIL: S7 timetest"; return 1; }
    grep -q "PASS: alarm and pause" "$LOG" && grep -q "PASS: nanosleep interrupted returned -EINTR with remaining time > 0" "$LOG" && grep -q "=== ALL SIGTESTS PASSED ===" "$LOG" || { echo "FAIL: S7 sigtest"; return 1; }
    grep -q "PASS: 3 concurrent processes with FPU/SSE completed without corruption" "$LOG" && grep -q "=== ALL FPUTESTS PASSED ===" "$LOG" || { echo "FAIL: S7 fputest"; return 1; }
    grep -q "MemTotal:" "$LOG" && grep -q "spin" "$LOG" && grep -q "responsive_under_two_spinners" "$LOG" && grep -q "timed.txt" "$LOG" || { echo "FAIL: S7 proc/ps/spin/timed"; return 1; }

    local BASELINE FINAL DIFF
    BASELINE=$(grep "sh: pid=" "$LOG" | head -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    FINAL=$(grep "sh: pid=" "$LOG" | tail -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    DIFF=$((BASELINE - FINAL))
    [ "$DIFF" -lt 0 ] && DIFF=$((-DIFF))
    [ "$DIFF" -le 8 ] || { echo "FAIL: S7 frame leak: $BASELINE vs $FINAL"; return 1; }
    record_pass "7" "Stage 16 Time, RTC, sleeping wait queue, procfs, scheduler, and responsiveness" "$(( $(date +%s) - T0 ))"
}

run_session_8() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s8")
    local LOG="$WORKDIR/s8.log"
    echo "[TEST] Session 8: Testing Newlib libc (libctest) and Lua 5.4 runtime..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD_T 45 libctest.elf
CMD lua.elf -e "print(1+1)"
CMD lua.elf /home/demo.lua
CMD ls /bin | lua.elf -e "for l in io.lines() do if l:find('elf') then print(l) end end" | head -n 4
CMD lua.elf -e "invalid lua syntax !!!"
CMD echo LUA_ERR=$?
CMD lua.elf -e "function f() f() end; f()"
CMD echo LUA_RECURSE_ERR=$?
CMD shinfo
CMD lua.elf /home/alloc.lua
CMD shinfo
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "\[libctest\] ALL TESTS PASSED" "$LOG" || { echo "FAIL: S8 libctest"; cat "$LOG"; return 1; }
    grep -q "^2$" "$LOG" || { echo "FAIL: S8 lua 1+1"; return 1; }
    grep -q "=== MyOS Lua 5.4 Demo ===" "$LOG" && grep -q "Fibonacci(10) = 55" "$LOG" && \
        grep -q "math: sin(pi/2)=1.0000" "$LOG" && grep -q "Sorted table of 100 elements" "$LOG" && \
        grep -q "File I/O read back line 1: Lua 5.4 file I/O test on MyOS" "$LOG" && \
        grep -q "=== Demo Complete ===" "$LOG" || { echo "FAIL: S8 demo.lua"; return 1; }
    grep -E -q "(agentctl.elf|argtest.elf)" "$LOG" || { echo "FAIL: S8 lua pipeline"; cat "$LOG"; return 1; }
    grep -q "LUA_ERR=1" "$LOG" && grep -q "stack overflow" "$LOG" && grep -q "LUA_RECURSE_ERR=1" "$LOG" || { echo "FAIL: S8 lua errors"; return 1; }
    grep -q "LUA_20MB_ALLOC_OK" "$LOG" || { echo "FAIL: S8 lua 20MB"; return 1; }
    local BASELINE FINAL DIFF
    BASELINE=$(grep "sh: pid=" "$LOG" | head -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    FINAL=$(grep "sh: pid=" "$LOG" | tail -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    DIFF=$((BASELINE - FINAL))
    [ "$DIFF" -lt 0 ] && DIFF=$((-DIFF))
    [ "$DIFF" -le 8 ] || { echo "FAIL: S8 frame leak: $BASELINE vs $FINAL"; return 1; }
    record_pass "8" "Testing Newlib libc (libctest) and Lua 5.4 runtime" "$(( $(date +%s) - T0 ))"
}

run_session_9() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s9")
    local LOG="$WORKDIR/s9.log"
    echo "[TEST] Session 9: Stage 18A /dev/fb0 mmap, mouse driver, and keyboard input layer..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD fbtest.elf
CMD mousetest.elf
CMD kbdtest.elf
CMD ls /dev/input
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    for m in "\[fbtest\] PASS" "\[mouse\] PS/2 mouse ready" "\[input\] input event layer ready" \
             "\[mousetest\] PASS: /dev/input is a directory" "\[mousetest\] PASS: 'mice' found in /dev/input" \
             "\[mousetest\] PASS: /dev/input/mice opened" "\[mousetest\] PASS: /dev/input/mouse0 is a character device" \
             "\[mousetest\] ALL MOUSE TESTS PASSED" "\[kbdtest\] PASS: /dev/input/kbd0 opened" \
             "\[kbdtest\] PASS: KDSKBMODE set K_OFF verified" "\[kbdtest\] ALL KEYBOARD TESTS PASSED" \
             "mice" "mouse0" "kbd0"; do
        grep -q "$m" "$LOG" || { echo "FAIL: S9 missing '$m'"; cat "$LOG"; return 1; }
    done
    record_pass "9" "Stage 18A /dev/fb0 mmap, mouse driver, and keyboard input layer" "$(( $(date +%s) - T0 ))"
}

run_session_10() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s10")
    local LOG="$WORKDIR/s10.log"
    echo "[TEST] Session 10: Stage 18A poll(), select(), non-blocking I/O, and libc flag translation tests..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD flagtest.elf
CMD polltest.elf
CMD gfxtest.elf
CMD shinfo
CMD gfxtest.elf
CMD shinfo
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "=== flagtest results: 43 passed, 0 failed ===" "$LOG" || { echo "FAIL: S10 flagtest"; cat "$LOG"; return 1; }
    grep -q "=== polltest results: 17 passed, 0 failed ===" "$LOG" || { echo "FAIL: S10 polltest"; return 1; }
    grep -q "=== gfxtest results: 29 passed, 0 failed ===" "$LOG" || { echo "FAIL: S10 gfxtest"; return 1; }
    local BASELINE FINAL DIFF
    BASELINE=$(grep "sh: pid=" "$LOG" | head -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    FINAL=$(grep "sh: pid=" "$LOG" | tail -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    DIFF=$((BASELINE - FINAL))
    [ "$DIFF" -lt 0 ] && DIFF=$((-DIFF))
    [ "$DIFF" -le 8 ] || { echo "FAIL: S10 frame leak: $BASELINE vs $FINAL"; return 1; }
    record_pass "10" "Stage 18A poll(), select(), non-blocking I/O, and libc flag translation tests" "$(( $(date +%s) - T0 ))"
}

run_session_10B() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s10B")
    local LOG="$WORKDIR/s10B.log"
    echo "[TEST] Session 10B: 4 Concurrent Processes + Preemption Spinner Stress Test & fsck.fat..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD_T 90 concur_test.elf
CMD sync
POWEROFF 30
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "\[concur_test\] PASS: 4 concurrent workers + spinner, no path corruption, zero leaks!" "$LOG" || { echo "FAIL: S10B concur_test"; cat "$LOG"; return 1; }
    "$FSCK_CMD" -v -n "$DISK" || { echo "FAIL: S10B fsck.fat after concur_test"; return 1; }

    local DISK2=$(mk_disk "s10B_suite")
    MYOS_DISK="$DISK2" python3 tools/test_concur_suite.py || { echo "FAIL: S10B test_concur_suite"; return 1; }
    "$FSCK_CMD" -v -n "$DISK2" || { echo "FAIL: S10B fsck.fat after test_concur_suite"; return 1; }
    record_pass "10B" "4 Concurrent Processes + Preemption Spinner Stress Test & fsck.fat" "$(( $(date +%s) - T0 ))"
}

run_session_11() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s11")
    local LOG="$WORKDIR/s11.log"
    echo "[TEST] Session 11: Stage 18A Demo Apps (paint, screenshot, view, gfxdemo) and Crash Safety..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD paint.elf --auto
CMD screenshot.elf /tmp/shot.bmp
CMD view.elf /share/sample.bmp --still
CMD gfxdemo.elf --still --timeout 500
CMD crash_safety_test.elf
CMD echo AFTER_CRASH=$?
CMD ls -l /tmp
CMD rm /tmp/shot.bmp
CMD rm /tmp/canvas.bmp
CMD sync
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "\[paint\] Automated test passed: saved canvas to /tmp/canvas.bmp" "$LOG" || { echo "FAIL: S11 paint"; cat "$LOG"; return 1; }
    grep -q "\[screenshot\] Saved 1024 x 768 screenshot to /tmp/shot.bmp" "$LOG" || { echo "FAIL: S11 screenshot"; return 1; }
    grep -q "\[view\] Displayed 128x128 image /share/sample.bmp" "$LOG" || { echo "FAIL: S11 view"; return 1; }
    grep -q "\[gfxdemo\] Still mode completed: 1024x768 reference frame rendered" "$LOG" || { echo "FAIL: S11 gfxdemo"; return 1; }
    grep -q "Process .* terminated (page fault at 0x00000000" "$LOG" && grep -q "AFTER_CRASH=139" "$LOG" || { echo "FAIL: S11 crash safety"; return 1; }
    grep -q "canvas.bmp" "$LOG" && grep -q "shot.bmp" "$LOG" || { echo "FAIL: S11 bmp files"; return 1; }
    record_pass "11" "Stage 18A Demo Apps (paint, screenshot, view, gfxdemo) and Crash Safety" "$(( $(date +%s) - T0 ))"
}

run_session_12() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s12")
    echo "[TEST] Session 12: Stage 18A Step 8 Monitor Screendump, Color Channels, Input Injection, and VGA Fallback..."
    MYOS_DISK="$DISK" python3 tools/test_step8.py || { echo "FAIL: S12 test_step8.py"; return 1; }
    record_pass "12" "Stage 18A Step 8 Monitor Screendump, Color Channels, Input Injection, and VGA Fallback" "$(( $(date +%s) - T0 ))"
}

run_session_13() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s13")
    local LOG13="$WORKDIR/s13.log"
    local LOG14="$WORKDIR/s14.log"
    echo "[TEST] Session 13: Stage 18B Step 6 Poweroff & Reboot with dirty filesystem buffer..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG13" --quiet <<'EOF'
BOOT 45
CMD echo DIRTY_DATA_BEFORE_POWEROFF > /dirty_test.txt
POWEROFF 20
EOF
    tr -d '\r' < "$LOG13" > "${LOG13}.tmp" && mv "${LOG13}.tmp" "$LOG13"
    grep -q "Powering off system" "$LOG13" || { echo "FAIL: S13 Powering off system"; cat "$LOG13"; return 1; }
    "$FSCK_CMD" -v -n "$DISK" || { echo "FAIL: S13 fsck.fat after poweroff"; return 1; }

    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG14" --quiet <<'EOF'
BOOT 45
REBOOT 20
EOF
    tr -d '\r' < "$LOG14" > "${LOG14}.tmp" && mv "${LOG14}.tmp" "$LOG14"
    grep -q "Rebooting system" "$LOG14" || { echo "FAIL: S13 Rebooting system"; cat "$LOG14"; return 1; }
    record_pass "13" "Stage 18B Step 6 Poweroff & Reboot with dirty filesystem buffer" "$(( $(date +%s) - T0 ))"
}

run_session_15() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s15")
    local LOG="$WORKDIR/s15.log"
    echo "[TEST] Session 15: Model-Based LFN Stress Test (500 ops) & Host fsck.fat/mdir Verification..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD shinfo
CMD_T 120 lfnstress
CMD sync
CMD shinfo
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "\[lfnstress\] Starting 500-op Model-Based LFN Stress Test..." "$LOG" || { echo "FAIL: S15 start"; cat "$LOG"; return 1; }
    grep -q "\[lfnstress\] Checkpoint op 500/500 PASSED" "$LOG" || { echo "FAIL: S15 op 500"; cat "$LOG"; return 1; }
    grep -q "\[lfnstress\] PASS: 500 ops verified against in-memory model!" "$LOG" || { echo "FAIL: S15 model"; return 1; }

    local BASELINE FINAL DIFF
    BASELINE=$(grep "sh: pid=" "$LOG" | head -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    FINAL=$(grep "sh: pid=" "$LOG" | tail -n 1 | sed -n 's/.*free_frames=\([0-9]*\).*/\1/p')
    DIFF=$((BASELINE - FINAL))
    [ "$DIFF" -lt 0 ] && DIFF=$((-DIFF))
    [ "$DIFF" -le 64 ] || { echo "FAIL: S15 frame leak: $BASELINE vs $FINAL"; return 1; }

    "$FSCK_CMD" -v -n "$DISK" || { echo "FAIL: S15 fsck.fat"; return 1; }
    local MDIR_FILE="$WORKDIR/s15_mdir.txt"
    local MODEL_COUNT MDIR_BRIEF_COUNT
    mdir -/ -i "$DISK" :: > "$MDIR_FILE"
    while read -r _ tag entry_name; do
        grep -F -q "$entry_name" "$MDIR_FILE" || { echo "FAIL: S15 missing '$entry_name' in mdir"; return 1; }
    done < <(grep "\[MODEL_ENTRY\]" "$LOG")
    MODEL_COUNT=$(grep -c "\[MODEL_ENTRY\]" "$LOG")
    MDIR_BRIEF_COUNT=$(mdir -b -/ -i "$DISK" ::/lfn_stress | wc -l)
    [ "$MODEL_COUNT" -eq "$MDIR_BRIEF_COUNT" ] || { echo "FAIL: S15 model count $MODEL_COUNT != disk $MDIR_BRIEF_COUNT"; return 1; }
    record_pass "15" "Model-Based LFN Stress Test (500 ops) & Host fsck.fat/mdir Verification" "$(( $(date +%s) - T0 ))"
}

run_session_16() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s16")
    local LOG="$WORKDIR/s16.log"
    echo "[TEST] Session 16: Kernel Agents (Capabilities, Delegation, Budgets, Audit Hash Chain, agentctl, -m 64 boot)..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD shinfo
CMD_T 90 agenttest
CMD agentctl list
CMD agentctl create cliagent --fs-read /home --exec /bin --cpu 500 --mem 64
CMD agentctl list
CMD cat /proc/agents/log
CMD cat /proc/agents/1/status
CMD agentctl kill 1
CMD shinfo
CMD sync
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    for m in "ALL AGENT TESTS PASSED!" "PASSED: Capability allowlist and denial enforcement OK" \
             "PASSED: Delegation narrowing enforced OK" "PASSED: CPU budget suspended runaway agent cleanly" \
             "PASSED: max_procs prevented fork storm" "PASSED: Verified .* audit log entries, SHA-256 hash chain 100% valid" \
             "PASSED: Zero physical frame leaks after agent teardown" "Agent .* created: cliagent" \
             "cliagent" "Agent 1 killed"; do
        grep -q "$m" "$LOG" || { echo "FAIL: S16 missing '$m'"; cat "$LOG"; return 1; }
    done
    MYOS_DISK="$DISK" bash tools/test_mem_budget.sh || return 1
    record_pass "16" "Kernel Agents (Capabilities, Delegation, Budgets, Audit Hash Chain, agentctl, -m 64 boot)" "$(( $(date +%s) - T0 ))"
}

run_session_17() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s17")
    local LOG="$WORKDIR/s17.log"
    echo "[TEST] Session 17: Intent Bus (intentd, libjson, libintent, peer identity, demo skills, approvals, intentctl, -m 64 boot)..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD shinfo
CMD intentctl stats
CMD_T 90 intenttest
SEND_LINE demoskills all &
WAIT 20 demoskills: provider serving mode
CMD intentctl list
CMD intentctl call sys.meminfo
CMD intentctl stats
CMD cat /proc/agents/log | tail -n 10
CMD shinfo
CMD sync
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    for m in "ALL INTENT BUS TESTS PASSED!" \
             "PASSED: JSON parser strictness, schema validation, and daemon fuzz-resilience OK" \
             "PASSED: Register + call round trip and schema rejection OK" \
             "PASSED: Identity enforcement and spoofing defense verified" \
             "PASSED: Confused deputy blocked by kernel capability sandbox" \
             "PASSED: Sensitive skill approval workflow verified" \
             "PASSED: Provider crash mid-call handled cleanly without caller hang" \
             "PASSED: Rate limit and in-flight cap enforced" \
             "PASSED: Verified .* audit log entries, SHA-256 hash chain 100% valid" \
             "PASSED: Zero frame leaks and zero leaked fds after 200 cycles" \
             "fs.list" "fs.delete"; do
        grep -q "$m" "$LOG" || { echo "FAIL: S17 missing '$m'"; cat "$LOG"; return 1; }
    done
    record_pass "17" "Intent Bus (intentd, libjson, libintent, peer identity, demo skills, approvals, intentctl, -m 64 boot)" "$(( $(date +%s) - T0 ))"
}

run_session_18() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s18")
    local LOG_LOW="$WORKDIR/s18_low.log"
    local LOG="$WORKDIR/s18.log"
    local HB_PORT=4445
    echo "[TEST] Session 18: Model Daemon, host bridge, token budgets, and agent loop..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --log "$LOG_LOW" --quiet <<'EOF'
BOOT 45
CMD shinfo
CMD cat /proc/meminfo
CMD intentctl stats
POWEROFF 15
EOF
    tr -d '\r' < "$LOG_LOW" > "${LOG_LOW}.tmp" && mv "${LOG_LOW}.tmp" "$LOG_LOW"
    grep -q "reg model.complete" "$LOG_LOW" || { echo "FAIL: S18 modeld -m 64"; cat "$LOG_LOW"; return 1; }
    grep -Eq "MemTotal:[[:space:]]+6[45][0-9]{3} kB" "$LOG_LOW" || { echo "FAIL: S18 MemTotal -m 64"; return 1; }

    python3 tools/hostbridge.py --host 127.0.0.1 --port "$HB_PORT" --backend mock > "$WORKDIR/hostbridge.log" 2>&1 &
    local HB_PID=$!
    python3 tools/vm_expect.py --wait-port "127.0.0.1:${HB_PORT}" --timeout 15 || { kill -9 "$HB_PID" 2>/dev/null || true; echo "FAIL: S18 hostbridge did not listen"; return 1; }

    local rc=0
    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --serial2 "tcp:127.0.0.1:${HB_PORT}" --log "$LOG" --quiet <<'EOF' || rc=$?
BOOT 45
SEND_LINE demoskills &
WAIT 20 demoskills: provider serving mode
CMD_T 90 modeltest
CMD_T 90 agentrun organizer --goal "list /home and summarize what is there"
CMD sync
POWEROFF 15
EOF
    kill -9 "$HB_PID" 2>/dev/null || true
    [ "$rc" -eq 0 ] || { echo "FAIL: S18 VM failed"; cat "$LOG"; return 1; }

    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    for m in "ALL MODEL DAEMON TESTS PASSED!" \
             "PASSED: COM2 raw device and framing resilience verified" \
             "PASSED: model.status and model.embed verified" \
             "PASSED: model.complete host backend returned text" \
             "PASSED: Local model is deterministic" \
             "PASSED: Token budget clamping and -EDQUOT properly enforced" \
             "PASSED: Model backend allowlist and delegation narrowing verified" \
             "PASSED: Prompt injection attempt thwarted" \
             "PASSED: 100 cycles completed with zero FD leaks" \
             "PASSED: Verified .* audit log entries; cryptographic hash chain 100% valid" \
             "Agent 'organizer' execution finished. Result: SUCCESS"; do
        grep -q "$m" "$LOG" || { echo "FAIL: S18 missing '$m'"; cat "$LOG"; return 1; }
    done
    mdir -i "$DISK" ::/home/out | grep -qi "agent-.*log" || { echo "FAIL: S18 /home/out/agent-*.log missing"; return 1; }
    grep -q "MOCK_SECRET_KEY_NOT_IN_GUEST_998877" "$LOG" && { echo "FAIL: S18 secret leaked to logs"; return 1; }
    disk_contains "MOCK_SECRET_KEY_NOT_IN_GUEST_998877" "$DISK" && { echo "FAIL: S18 secret leaked to disk"; return 1; }
    record_pass "18" "Model Daemon, host bridge, token budgets, and agent loop" "$(( $(date +%s) - T0 ))"
}

run_session_19() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s19")
    local LOG="$WORKDIR/s19.log"
    echo "[TEST] Session 19: The Agent Desktop, accessibility tree, window capabilities, trusted approval UI, and killswitch..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD shinfo
CMD agentctl create winagent --window-observe uidemo --window-act uidemo
CMD cat /proc/agents/1/caps
CMD_T 45 desktest.elf
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "ALL AGENT DESKTOP TESTS PASSED!" "$LOG" || { echo "FAIL: S19 desktest"; cat "$LOG"; return 1; }
    grep -E -q "PASSED: Killswitch state transitions and (audit logging|timer-tick preemption) verified" "$LOG" || { echo "FAIL: S19 killswitch"; return 1; }
    grep -q "PASSED: Window capabilities and delegation narrowing verified" "$LOG" || { echo "FAIL: S19 window caps"; return 1; }
    grep -q "PASSED: Accessibility tree and action protocol round-trip verified" "$LOG" || { echo "FAIL: S19 a11y"; return 1; }
    grep -q "PASSED: Zero physical frame leaks after agent desktop operations" "$LOG" || { echo "FAIL: S19 leaks"; return 1; }
    grep -q "WindowObserve:	uidemo" "$LOG" && grep -q "WindowAct:	uidemo" "$LOG" || { echo "FAIL: S19 caps proc"; return 1; }
    mdir -i "$DISK" ::/etc/agents.d | grep -qi "organizer.conf" || { echo "FAIL: S19 organizer.conf"; return 1; }
    mdir -i "$DISK" ::/etc/agents.d | grep -qi "explainer.conf" || { echo "FAIL: S19 explainer.conf"; return 1; }
    mdir -i "$DISK" ::/etc/agents.d | grep -qi "terminal.*conf" || { echo "FAIL: S19 terminal-helper.conf"; return 1; }
    MYOS_DISK="$DISK" python3 tools/test_step6.py || { echo "FAIL: S19 test_step6.py"; return 1; }
    record_pass "19" "The Agent Desktop, accessibility tree, window capabilities, trusted approval UI, and killswitch" "$(( $(date +%s) - T0 ))"
}

run_session_20() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s20")
    local LOG_LOW="$WORKDIR/s20_low.log"
    local LOG="$WORKDIR/s20.log"
    echo "[TEST] Session 20: Persistent agent memory (principals, memd, memctl) and semantic file index (indexd)..."
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --log "$LOG_LOW" --quiet <<'EOF'
BOOT 45
CMD shinfo
CMD cat /proc/meminfo
CMD agentctl create pagent --principal alice --mem-read priv --mem-write priv --bus-call mem.
CMD agentctl status 1
CMD cat /proc/agents/1/caps
POWEROFF 15
EOF
    tr -d '\r' < "$LOG_LOW" > "${LOG_LOW}.tmp" && mv "${LOG_LOW}.tmp" "$LOG_LOW"
    grep -q "reg mem.put" "$LOG_LOW" && grep -q "reg fs.search" "$LOG_LOW" || { echo "FAIL: S20 -m 64 daemons"; cat "$LOG_LOW"; return 1; }
    grep -Eq "MemTotal:[[:space:]]+6[45][0-9]{3} kB" "$LOG_LOW" || { echo "FAIL: S20 MemTotal"; return 1; }
    grep -q "Principal:.*alice" "$LOG_LOW" && grep -q "MemRead:	priv" "$LOG_LOW" && grep -q "MemWrite:	priv" "$LOG_LOW" || { echo "FAIL: S20 caps"; return 1; }

    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --log "$LOG" --quiet <<'EOF'
BOOT 45
CMD_T 120 memdtest
CMD memctl list alice
CMD sync
POWEROFF 15
EOF
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "ALL MEMORY TESTS PASSED!" "$LOG" || { echo "FAIL: S20 memdtest"; cat "$LOG"; return 1; }
    grep -q "FAILED:" "$LOG" && { echo "FAIL: S20 memdtest FAILED line"; cat "$LOG"; return 1; }
    for t in "Stable principals" "Kernel-vouched principal" "memd put/search" "CAP_MEM_READ/WRITE namespace" \
             "Provenance:" "Crash safety" "mem.forget physically" "indexd: fs.search filtered" "Audit chain records"; do
        grep -q "PASSED: $t" "$LOG" || { echo "FAIL: S20 missing '$t'"; return 1; }
    done
    if disk_contains "ROTATION123" "$DISK"; then echo "FAIL: S20 deleted memory on disk"; return 1; fi
    disk_contains "LIVEMARKER_KEEP_7788" "$DISK" || { echo "FAIL: S20 live marker missing"; return 1; }
    mdir -i "$DISK" ::/etc | grep -qi "memory.*conf" && mdir -i "$DISK" ::/etc | grep -qi "index.*conf" || { echo "FAIL: S20 conf files"; return 1; }
    record_pass "20" "Persistent agent memory (principals, memd, memctl) and semantic file index (indexd)" "$(( $(date +%s) - T0 ))"
}

run_session_21() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s21")
    local LOG_LOW="$WORKDIR/s21_low.log"
    local LOG="$WORKDIR/s21.log"
    echo "[TEST] Session 21: Real networking, VirtIO net, TLS, and Agent-Safe Network Gateway..."

    python3 tools/testnet_server.py --cert-only > "$WORKDIR/testnet_cert.log" 2>&1 || { cat "$WORKDIR/testnet_cert.log"; echo "FAIL: S21 testnet cert-only"; return 1; }
    python3 tools/testnet_server.py > "$WORKDIR/testnet.log" 2>&1 &
    local TN_PID=$!
    python3 tools/vm_expect.py --wait-port "127.0.0.1:8080" --timeout 45 || { kill -9 "$TN_PID" 2>/dev/null || true; echo "FAIL: S21 testnet_server 8080"; cat "$WORKDIR/testnet.log" 2>/dev/null || true; return 1; }
    python3 tools/vm_expect.py --wait-port "127.0.0.1:8443" --timeout 45 || { kill -9 "$TN_PID" 2>/dev/null || true; echo "FAIL: S21 testnet_server 8443"; cat "$WORKDIR/testnet.log" 2>/dev/null || true; return 1; }

    if [ -f "build/ssl/test_ca.crt" ]; then
        mcopy -o -i "$DISK" build/ssl/test_ca.crt "::/etc/ssl/anchors.pem"
    fi
    printf '{TESTNET_TOKEN}=Bearer topsecret-test-token-12345\n' > "$WORKDIR/testagent.conf"
    mcopy -o -i "$DISK" "$WORKDIR/testagent.conf" "::/etc/net-secrets.d/testagent.conf"

    local rc=0
    python3 tools/vm_expect.py --disk "$DISK" --mem 64 --net --log "$LOG_LOW" --quiet <<'EOF' || rc=$?
BOOT 45
CMD shinfo
CMD cat /proc/meminfo
CMD cat /proc/pci
CMD cat /proc/net/dev
POWEROFF 15
EOF
    if [ "$rc" -ne 0 ]; then kill -9 "$TN_PID" 2>/dev/null || true; cat "$LOG_LOW"; return 1; fi
    tr -d '\r' < "$LOG_LOW" > "${LOG_LOW}.tmp" && mv "${LOG_LOW}.tmp" "$LOG_LOW"
    grep -q "reg net.http" "$LOG_LOW" && grep -q "1af4:1000" "$LOG_LOW" && grep -q "eth0:" "$LOG_LOW" && grep -q "lo:" "$LOG_LOW" || {
        kill -9 "$TN_PID" 2>/dev/null || true; echo "FAIL: S21 -m 64 net check"; cat "$LOG_LOW"; return 1
    }

    python3 tools/vm_expect.py --disk "$DISK" --mem 256 --net --log "$LOG" --quiet <<'EOF' || rc=$?
BOOT 45
CMD ifconfig eth0 10.0.2.15 netmask 255.255.255.0 gateway 10.0.2.2
CMD ifconfig
CMD ping -c 2 10.0.2.2
CMD_T 150 nettest
CMD cat /proc/sys/net/killswitch
CMD netstat -a
POWEROFF 15
EOF
    kill -9 "$TN_PID" 2>/dev/null || true
    [ "$rc" -eq 0 ] || { echo "FAIL: S21 VM failed"; cat "$LOG"; return 1; }
    tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    grep -q "ALL PHASE 6 NETWORK TESTS PASSED!" "$LOG" || { echo "FAIL: S21 nettest"; cat "$LOG"; return 1; }
    grep -q "FAILED:" "$LOG" && { echo "FAIL: S21 FAILED line"; cat "$LOG"; return 1; }
    for t in "Network hardware and interfaces" "Direct agent socket isolation" "Strict URL parser rejection rules" \
             "Domain allowlist strict label boundary matching" "SSRF prevention" "Agent gateway HTTP GET" \
             "Secret injection" "Secret scrubbing" "Redirect security" "Slow-loris and endless headers defense" \
             "Per-agent rate limiting" "DNS rebinding defense" "max_net_bytes budget enforcement" "Killswitch security" \
             "BearSSL TLS 1.2 client handshake" "TLS negatives" "1MB checksummed TCP transfer" \
             "200 connect/transfer/close socket cycles" "modeld direct backend" "SHA-256 hash chain"; do
        grep -q "PASSED:.*$t" "$LOG" || { echo "FAIL: S21 missing '$t'"; return 1; }
    done
    record_pass "21" "Real networking, VirtIO net, TLS, and Agent-Safe Network Gateway" "$(( $(date +%s) - T0 ))"
}

run_session_22() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s22")
    MYOS_DISK="$DISK" bash tools/test_session22.sh || return 1
    record_pass "22" "x86-64 Long Mode, UEFI Boot, >4GB RAM, and CPU Hardening Suite" "$(( $(date +%s) - T0 ))"
}

run_session_23() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s23")
    MYOS_DISK="$DISK" bash tools/test_session23.sh || return 1
    record_pass "23" "Linux ABI Compatibility, Musl Libc, BusyBox, Lua, Python, TCC Self-Hosting" "$(( $(date +%s) - T0 ))"
}

run_session_24() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s24")
    MYOS_DISK="$DISK" bash tools/test_session24.sh || return 1
    record_pass "24" "POSIX Threads, Futex, Signal Routing, and Task Groups" "$(( $(date +%s) - T0 ))"
}

run_session_25() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s25")
    MYOS_DISK="$DISK" bash tools/test_session25.sh || return 1
    record_pass "25" "VirtIO-Blk DMA, VirtIO-Net, Dynamic Linking, Epoll, Limits & Leak Suite" "$(( $(date +%s) - T0 ))"
}

run_session_26() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s26")
    MYOS_DISK="$DISK" bash tools/test_session26.sh || return 1
    record_pass "26" "Stage C Real Software Ecosystem & Agent Sandboxes" "$(( $(date +%s) - T0 ))"
}

run_session_27() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s27")
    MYOS_DISK="$DISK" bash tools/test_session27.sh || return 1
    record_pass "27" "FAT32 Big Files (1.5GB), 5000-Entry Dir, 64KB Clusters & Bcache Throughput" "$(( $(date +%s) - T0 ))"
}

run_session_28() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s28")
    MYOS_DISK="$DISK" bash tools/test_session28.sh || return 1
    MYOS_DISK="$DISK" bash tools/test_xsave.sh || return 1
    record_pass "28" "C++ Toolchain, llama.cpp (AVX2/SSE2), modeld, modelctl & GBNF Grammar" "$(( $(date +%s) - T0 ))"
}

run_session_29() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s29")
    MYOS_DISK="$DISK" bash tools/test_session29.sh || return 1
    record_pass "29" "OpenSSL 3.4.0, CA Bundle, Ed25519 mpkg Package Manager & 20-Seed Fault Injection" "$(( $(date +%s) - T0 ))"
}

run_session_30() {
    local T0=$(date +%s)
    MYOS_DISK="$BASE_DISK" bash tools/test_flow.sh || return 1
    record_pass "30" "Kernel IFC propagation and direct network sink" "$(( $(date +%s) - T0 ))"
}

# =============================================================================
# Parallel scheduler (per-worker disk copies, zero shared state)
# =============================================================================
run_session_31() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s31")
    echo "[TEST] Session 31: AI loop end to end (ask, skilld, model adapters, approvals)..."
    python3 tools/test_model_adapters.py || { echo "FAIL: S31 model adapters"; return 1; }
    MYOS_TMPDIR="$WORKDIR" python3 tools/test_ai_loop.py --disk "$DISK" || { echo "FAIL: S31 AI loop"; return 1; }
    record_pass "31" "AI loop end to end (ask, skilld, model adapters, approvals)" "$(( $(date +%s) - T0 ))"
}

run_session_32() {
    local T0=$(date +%s)
    local DISK=$(mk_disk "s32")
    echo "[TEST] Session 32: Desktop shell, apps, app sandbox and assistant window..."
    make -s myos-desktop.iso || { echo "FAIL: S32 desktop ISO"; return 1; }
    MYOS_TMPDIR="$WORKDIR" python3 tools/test_desktop.py --disk "$DISK" --keep "$FAILED_LOGS" || { echo "FAIL: S32 desktop"; return 1; }
    record_pass "32" "Desktop shell, apps, app sandbox and assistant window" "$(( $(date +%s) - T0 ))"
}

# Drivers and file systems: every tools/hwtest_*.py is one self-contained test
run_session_33() {
    local T0=$(date +%s)
    echo "[TEST] Session 33: Drivers and file systems..."
    # Some of them use the small build; made here, so that they do not all build it at once
    make -s TINY=1 all || { echo "FAIL: S33 small build"; return 1; }
    local LOGS="$WORKDIR/s33" JOBS=2
    mkdir -p "$LOGS"
    [ "$MAX_JOBS" -lt 2 ] && JOBS=1
    if ! ls tools/test_mount.py tools/hwtest_*.py | MYOS_TMPDIR="$WORKDIR" xargs -P "$JOBS" -I{} sh -c \
        'l="$1/$(basename {}).log"; if python3 {} > "$l" 2>&1; then echo "[S33] {} ok"; else tail -c 3000 "$l"; echo "FAIL: S33 {}"; exit 1; fi' sh "$LOGS"; then
        return 1
    fi
    record_pass "33" "Drivers and file systems" "$(( $(date +%s) - T0 ))"
}

# Half the processors: several sessions start more than one virtual machine
DEFAULT_JOBS=$(( $(nproc 2>/dev/null || echo 2) / 2 ))
if [ "$DEFAULT_JOBS" -gt 4 ]; then DEFAULT_JOBS=4; fi
if [ "$DEFAULT_JOBS" -lt 1 ]; then DEFAULT_JOBS=1; fi
MAX_JOBS="${MYOS_JOBS:-$DEFAULT_JOBS}"

if [ -n "${MYOS_SESSIONS:-}" ]; then
    read -r -a WORK_UNITS <<< "$MYOS_SESSIONS"
else
    # Order longest tasks first for optimal parallel packing
    WORK_UNITS=(1_4 28 33 32 27 29 30 31 23 26 21 20 25 10B 15 18 24 19 22 17 16 12 11 10 8 7 6 9 13 5)
fi

echo "[SUITE] Running ${#WORK_UNITS[@]} session unit(s) with MYOS_JOBS=$MAX_JOBS (KVM=$([ -r /dev/kvm ] && [ -w /dev/kvm ] && [ "${MYOS_NO_KVM:-0}" != "1" ] && echo yes || echo no))"

declare -A PID_TO_UNIT=()
FAILED_UNITS=()

reap_one() {
    local waited_pid=""
    if wait -n -p waited_pid; then
        local u="${PID_TO_UNIT[$waited_pid]:-unknown}"
        echo "[SUITE] Unit $u finished OK"
        unset "PID_TO_UNIT[$waited_pid]"
    else
        local rc=$?
        local u="${PID_TO_UNIT[$waited_pid]:-unknown}"
        mkdir -p "$FAILED_LOGS" && cp "$WORKDIR/unit_${u}.log" "$FAILED_LOGS/" || true
        echo "[SUITE] Unit $u FAILED (rc=$rc), log: $FAILED_LOGS/unit_${u}.log"
        FAILED_UNITS+=("$u")
        unset "PID_TO_UNIT[$waited_pid]"
    fi
}

launch_unit() {
    local u="$1"
    local ulog="$WORKDIR/unit_${u}.log"
    (
        set -euo pipefail
        trap 'rm -f "$WORKDIR/disk_s${u}.img" "$WORKDIR/disk_${u}.img"' EXIT
        "run_session_${u}"
    ) > "$ulog" 2>&1 &
    local pid=$!
    PID_TO_UNIT[$pid]="$u"
    PIDS_TO_KILL+=("$pid")
}

for u in "${WORK_UNITS[@]}"; do
    while [ "${#PID_TO_UNIT[@]}" -ge "$MAX_JOBS" ]; do
        reap_one
    done
    launch_unit "$u"
done

while [ "${#PID_TO_UNIT[@]}" -gt 0 ]; do
    reap_one
done

# Print full logs for any failed unit
if [ "${#FAILED_UNITS[@]}" -gt 0 ]; then
    echo "============================================================"
    echo "FAILED UNITS: ${FAILED_UNITS[*]}"
    echo "============================================================"
    for u in "${FAILED_UNITS[@]}"; do
        echo "---------- LOG FOR FAILED UNIT $u ----------"
        cat "$WORKDIR/unit_${u}.log" || true
        echo "---------- END LOG FOR UNIT $u ----------"
    done
fi

SUITE_ELAPSED=$(( $(date +%s) - SUITE_T0 ))

echo ""
echo "============================================================"
echo "ONE-LINE-PER-SESSION SUMMARY"
echo "============================================================"
CANONICAL_ORDER=(1 2 3 4 5 6 7 8 9 10 10B 11 12 13 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33)
for s in "${CANONICAL_ORDER[@]}"; do
    if [ -f "$WORKDIR/status_${s}.txt" ]; then
        cat "$WORKDIR/status_${s}.txt"
    fi
done
echo "============================================================"
echo "TOTAL WALL-CLOCK: ${SUITE_ELAPSED}s (MYOS_JOBS=$MAX_JOBS)"
if [ "${#FAILED_UNITS[@]}" -eq 0 ]; then
    echo "ALL TESTS PASSED!"
    echo "============================================================"
    exit 0
else
    echo "SUITE FAILED (${#FAILED_UNITS[@]} failed unit(s): ${FAILED_UNITS[*]})"
    echo "============================================================"
    exit 1
fi
