#!/bin/bash
# Did a key number get worse than on the base branch? Both kernels run on this machine, in turns, because
# two CI machines are never equally fast. Usage: ci.sh BASE_COMMIT
set -euo pipefail
cd "$(dirname "$0")/../.."
BASE=$1
OUT=${BENCH_OUT:-bench_ci}
WORK=$(mktemp -d "${TMPDIR:-/var/tmp}/bench_base.XXXXXX")
trap 'git worktree remove --force "$WORK/tree" 2>/dev/null || true; rm -rf "$WORK"' EXIT
git worktree add --detach "$WORK/tree" "$BASE" > /dev/null
make -s -C "$WORK/tree" -j"$(nproc)" > "$WORK/make.log" 2>&1 || { tail -20 "$WORK/make.log"; exit 1; }
ONLY=$(python3 -c 'import json; print(",".join(json.load(open("tools/bench/tolerances.json"))["metrics"]))')
for round in 1 2 3; do
    python3 tools/bench/run.py --guests myos --out "$OUT" --only "$ONLY" --label "old$round" --iso "$WORK/tree/myos.iso"
    python3 tools/bench/run.py --guests myos --out "$OUT" --only "$ONLY" --label "new$round" --iso myos.iso
done
python3 tools/bench/compare.py --gate tools/bench/tolerances.json \
    "$OUT/myos-old1.json,$OUT/myos-old2.json,$OUT/myos-old3.json" "$OUT/myos-new1.json,$OUT/myos-new2.json,$OUT/myos-new3.json"
