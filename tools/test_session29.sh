#!/bin/bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
cd "$(dirname "$0")/.."

TMPBASE="${MYOS_TMPDIR:-/var/tmp}"
[ -d "$TMPBASE" ] && [ -w "$TMPBASE" ] || TMPBASE="/tmp"
WORKDIR=$(mktemp -d "${TMPBASE}/myos_s29.XXXXXX")
trap 'rm -rf "$WORKDIR"' EXIT

SRC_DISK="${MYOS_DISK:-disk.img}"
if [ ! -f "$SRC_DISK" ]; then
    echo "FAIL: $SRC_DISK missing"
    exit 1
fi

TESTDISK="$WORKDIR/s29.img"
cp --sparse=always "$SRC_DISK" "$TESTDISK"

LOG="$WORKDIR/s29.log"
echo "[S29] Running OpenSSL 3.4.0 + CA bundle + RTC + mpkg signed install/dep/autoremove/rollback + tamper + 20-seed fault injection..."
python3 tools/vm_expect.py --disk "$TESTDISK" --mem 512 --log "$LOG" --quiet --timeout 240 <<'EOF'
BOOT 60
CMD openssl version
CMD ssltest
CMD mpkg search
CMD mpkg info hello-mpkg
CMD mpkg install hello-mpkg
CMD /usr/bin/hello-mpkg
CMD /usr/bin/tree /etc/mpkg
CMD mpkg install jq
CMD /usr/bin/jq -n '{"myos":"mpkg_ok"}'
CMD mpkg list
CMD mpkg remove tree
CMD mpkg remove hello-mpkg
CMD mpkg autoremove
CMD mpkg history
CMD mpkg doctor
CMD busybox sh -c 'mkdir -p /tmp/badrepo && cp /var/cache/mpkg/repo/* /tmp/badrepo/ && echo TAMPER >> /tmp/badrepo/INDEX.tsv && (mpkg search --repo /tmp/badrepo && echo BAD_INDEX_ACCEPTED || echo BAD_INDEX_REJECTED)'
CMD busybox sh -c 'mkdir -p /tmp/badpkg && cp /var/cache/mpkg/repo/* /tmp/badpkg/ && printf X >> /tmp/badpkg/tree-1.0.0.tar.gz && (mpkg install tree --repo /tmp/badpkg && echo BAD_PKG_ACCEPTED || echo BAD_PKG_REJECTED)'
CMD_T 120 busybox sh -c 'set -e; ok=0; for s in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do case $((s % 3)) in 0) st=after_stage;; 1) st=mid_commit;; 2) st=pre_done;; esac; mpkg remove tree >/dev/null 2>&1 || true; mpkg install tree --fault-inject "$st" >/dev/null 2>&1 || true; mpkg doctor >/dev/null; ok=$((ok+1)); done; echo "MPKG_FAULT_SEEDS_OK count=$ok"'
CMD mpkg install tree
CMD mpkg rollback
CMD mpkg doctor
POWEROFF 20
EOF

tr -d '\r' < "$LOG" > "${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"

grep -q "OpenSSL 3.4.0" "$LOG" || { echo "FAIL: S29 openssl version missing"; tail -n 50 "$LOG"; exit 1; }
grep -q "SSL_ALL_TESTS_PASSED" "$LOG" || { echo "FAIL: S29 ssltest failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "MPKG_INSTALL_OK hello-mpkg 1.0.0" "$LOG" || { echo "FAIL: S29 hello-mpkg install failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "HELLO_MPKG_OK v1.0.0" "$LOG" || { echo "FAIL: S29 /usr/bin/hello-mpkg execution failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "repo.pub" "$LOG" || { echo "FAIL: S29 /usr/bin/tree output missing"; tail -n 50 "$LOG"; exit 1; }
grep -q "mpkg_ok" "$LOG" || { echo "FAIL: S29 /usr/bin/jq execution failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "required by 'hello-mpkg'" "$LOG" || { echo "FAIL: S29 reverse-dep remove protection failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "MPKG_AUTOREMOVE_OK removed=1" "$LOG" || { echo "FAIL: S29 autoremove failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "BAD_INDEX_REJECTED" "$LOG" || { echo "FAIL: S29 tampered index not rejected"; tail -n 50 "$LOG"; exit 1; }
grep -q "BAD_PKG_REJECTED" "$LOG" || { echo "FAIL: S29 tampered package not rejected"; tail -n 50 "$LOG"; exit 1; }
grep -q "MPKG_FAULT_SEEDS_OK count=20" "$LOG" || { echo "FAIL: S29 20-seed fault injection failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "MPKG_ROLLBACK_OK" "$LOG" || { echo "FAIL: S29 rollback failed"; tail -n 50 "$LOG"; exit 1; }
grep -q "MPKG_DOCTOR_OK.*errors=0" "$LOG" || { echo "FAIL: S29 doctor reported errors"; tail -n 50 "$LOG"; exit 1; }

echo "[S29] Key output:"
grep -E "OpenSSL 3\.4\.0|SSL_|MPKG_|HELLO_MPKG_OK|BAD_INDEX_REJECTED|BAD_PKG_REJECTED" "$LOG" | head -n 30
echo "[PASS] Session 29 OpenSSL 3.4.0, CA Bundle, Ed25519 mpkg & 20-Seed Fault Injection PASSED!"
