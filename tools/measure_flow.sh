#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
baseline_iso=${1:?Usage: tools/measure_flow.sh /path/to/pre-IFC/myos.iso}
flow_iso=${MYOS_ISO:-myos.iso}
work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos_flowbench.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
cp --sparse=always "${MYOS_DISK:-disk.img}" "$work/base.img"
tools/myos-gcc -O2 userland/flowbench.c -o userland/flowbench.elf
mcopy -o -i "$work/base.img" userland/flowbench.elf ::/bin/flowbench.elf
for configuration in baseline flow; do
    iso=$baseline_iso
    [[ "$configuration" != flow ]] || iso=$flow_iso
    disk="$work/$configuration.img"
    cp --sparse=always "$work/base.img" "$disk"
    log="$work/$configuration.log"
    {
        echo 'BOOT 60'
        echo 'CMD_T 120 /bin/flowbench.elf clean'
        [[ "$configuration" != flow ]] || echo 'CMD_T 120 /bin/flowbench.elf tainted'
        echo 'POWEROFF 20'
    } | python3 tools/vm_expect.py --disk "$disk" --iso "$iso" --log "$log" --quiet --timeout 180
    echo "=== $configuration ==="
    tr -d '\r' < "$log" | grep '^FLOW_BENCH'
done
python3 - "$work/baseline.log" "$work/flow.log" <<'PY'
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path
pattern = re.compile(r'^FLOW_BENCH (clean|tainted) (\w+) run=(\d+) iterations=(\d+) cycles=(\d+)$', re.M)
groups = {}
for configuration, filename in zip(('baseline', 'flow'), sys.argv[1:]):
    samples = defaultdict(list)
    for mode, operation, run, iterations, cycles in pattern.findall(Path(filename).read_text(errors='replace')):
        samples[mode, operation].append(int(cycles) / int(iterations))
    for key, values in samples.items():
        if len(values) != 5:
            raise SystemExit(f'{configuration}: {key} expected 5 samples, got {len(values)}')
        groups[configuration, *key] = statistics.median(values)
print('operation baseline_cycles flow_clean_cycles change_pct flow_tainted_cycles')
for op in ('getpid', 'pipe_roundtrip', 'unix_roundtrip', 'tmpfs_roundtrip'):
    before = groups['baseline', 'clean', op]
    after = groups['flow', 'clean', op]
    tainted = groups['flow', 'tainted', op]
    print(f'{op} {before:.2f} {after:.2f} {(after / before - 1) * 100:+.2f} {tainted:.2f}')
PY
