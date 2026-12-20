#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos_flow_policy.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra tools/flow_store_test.c src/flow_store.c src/sha256.c -o "$work/flow_store_test"
"$work/flow_store_test"
disk="$work/guest.img"
cp --sparse=always "${MYOS_DISK:-disk.img}" "$disk"
mcopy -o -i "$disk" userland/flowtest.elf ::/bin/flowtest.elf
mkdir "$work/config"
cp userland/data/flow.d/* "$work/config/"

printf '\nWORKSPACE_REVIEW 9\n' >> "$work/config/tags.conf"
printf '\ndeny sink=network when taint has UNKNOWN_TAG\n' >> "$work/config/default.policy"
if python3 tools/flow_compile.py "$work/config" "$work/compiled.bin" > "$work/bad.log" 2>&1; then
    echo "FLOW_COMPILER_FAIL unknown tag accepted"
    exit 1
fi
grep -F "unknown label 'UNKNOWN_TAG'" "$work/bad.log"
sed -i 's/UNKNOWN_TAG/WORKSPACE_REVIEW/' "$work/config/default.policy"
printf 'WORKSPACE_SEND 10\n' >> "$work/config/tags.conf"
printf 'deny sink=syscall:sendto when taint has WORKSPACE_SEND\n' >> "$work/config/default.policy"
python3 tools/flow_compile.py "$work/config" "$work/compiled.bin"

for mode in allow deny syscall; do
    if [[ "$mode" == deny ]]; then
        mcopy -o -i "$disk" "$work/compiled.bin" ::/etc/flow.d/compiled.bin
    fi
    log="${MYOS_FLOW_POLICY_LOG:-$work/policy}-$mode.log"
    if ! python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" --log "$log" --quiet <<EOF
BOOT 60
CMD /bin/flowtest.elf policy-$mode
CMD cat /proc/agents/log
POWEROFF 20
EOF
    then
        cat "$log"
        exit 1
    fi
    marker="FLOW_CUSTOM_POLICY_${mode^^}_PASS"
    grep -q '^\[flow\] Loaded' "$log" || { cat "$log"; exit 1; }
    grep -q "^$marker" "$log" || { cat "$log"; exit 1; }
    if [[ "$mode" == syscall ]]; then
        grep -q "flow allow net.connect labels=00000400" "$log" &&
        grep -q "flow deny net.sendto labels=00000400" "$log" || { cat "$log"; exit 1; }
    else
        grep -q "flow $mode net.connect labels=00000200" "$log" || { cat "$log"; exit 1; }
    fi
    echo "$marker"
done
