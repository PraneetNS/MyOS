#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

test_case="${1:-}"
if [[ ! "$test_case" =~ ^[a-z]*$ ]]; then
    echo "Invalid memory budget case" >&2
    exit 2
fi
work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos_membudget.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
log="${MYOS_MEM_SERIAL_LOG:-$work/serial.log}"
disk="$work/disk.img"
cp --sparse=always "${MYOS_DISK:-disk.img}" "$disk"
mcopy -o -i "$disk" userland/membudgettest.elf ::/bin/membudgettest.elf

python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" --log "$log" --quiet --timeout 180 <<EOF
BOOT 60
CMD_T 90 /bin/membudgettest.elf $test_case
CMD echo MEM_BUDGET_SHELL_RESPONSIVE
POWEROFF 20
EOF
tr -d '\r' < "$log" | grep -E '^MEM_BUDGET_'
grep -q '^MEM_BUDGET_ALL_PASSED' "$log"
grep -q '^MEM_BUDGET_SHELL_RESPONSIVE' "$log"
