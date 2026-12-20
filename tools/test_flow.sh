#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos_flow.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
log="${MYOS_FLOW_SERIAL_LOG:-$work/serial.log}"
disk="$work/disk.img"
cp --sparse=always "${MYOS_DISK:-disk.img}" "$disk"
mcopy -o -i "$disk" userland/flowtest.elf ::/bin/flowtest.elf

if ! python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" --log "$log" --quiet --timeout 120 <<EOF
BOOT 60
CMD_T 60 /bin/flowtest.elf
CMD cat /proc/agents/log
CMD echo FLOW_SHELL_RESPONSIVE
POWEROFF 20
EOF
then
    cat "$log"
    exit 1
fi
tr -d '\r' < "$log" | grep -E '^FLOW_(ROW_|FAIL|ALL_PASSED|SHELL_RESPONSIVE)' || true
grep -q '^\[flow\] Loaded' "$log" || { cat "$log"; exit 1; }
for row in pipe unix-socket tmpfs-reopen-read tmpfs-mmap fork-exec-monotonic loopback-provenance secret-network-sink fat-write fat-read fat-rename exec-taint exec-mmap exec-mprotect; do
    grep -q "^FLOW_ROW_PASS $row" "$log" || exit 1
done
for sink in connect send sendto; do
    grep -q "flow deny net.$sink labels=00000008" "$log" || exit 1
done
for sink in execve mmap mprotect; do
    grep -q "flow deny exec.$sink labels=00000002" "$log" || exit 1
done
grep -q '^FLOW_ALL_PASSED' "$log"
grep -q '^FLOW_SHELL_RESPONSIVE' "$log"
python3 - "$log" <<'PY'
import hashlib
import re
import struct
import sys
from pathlib import Path

record = re.compile(r'^ENTRY seq=(\d+) id=(\d+) tick=(\d+) time=(\d+) type=(\d+)\([^)]*\) detail="(.*)" prev=([0-9a-f]{64}) hash=([0-9a-f]{64})$')
last = None
count = 0
for line in Path(sys.argv[1]).read_text(errors="replace").splitlines():
    match = record.fullmatch(line)
    if match is None:
        continue
    seq, agent, tick, timestamp, event = map(int, match.groups()[:5])
    detail, prev, digest = match.groups()[5:]
    payload = struct.pack("<IIIII64s", seq, agent, tick, timestamp, event, detail.encode())
    if hashlib.sha256(bytes.fromhex(prev) + payload).hexdigest() != digest:
        raise SystemExit(f"Audit hash mismatch at sequence {seq}")
    if last is not None and last != (seq - 1, prev):
        raise SystemExit(f"Audit chain discontinuity at sequence {seq}")
    last = (seq, digest)
    count += 1
if not count:
    raise SystemExit("No complete audit records")
print(f"FLOW_AUDIT_CHAIN_VERIFIED {count} entries (last sequence {last[0]})")
PY

reboot_log="$log.reboot"
if ! python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" --log "$reboot_log" --quiet --timeout 120 <<EOF
BOOT 60
CMD_T 60 /bin/flowtest.elf persist-check
POWEROFF 20
EOF
then
    cat "$reboot_log"
    exit 1
fi
grep -q '^\[flow\] Loaded' "$reboot_log" || { cat "$reboot_log"; exit 1; }
grep -q '^FLOW_FILE_REBOOT_PASS' "$reboot_log" || { cat "$reboot_log"; exit 1; }
echo "FLOW_FILE_REBOOT_PASS"
