#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

if [ "$#" -ne 4 ]; then
    echo "Usage: bash tools/run_llama_eval.sh MODEL_NAME GGUF_FILE 30|100 OUTPUT_DIR" >&2
    exit 2
fi
model=$1
weights=$2
size=$3
out=$4
if [[ ! "$model" =~ ^[a-z0-9][a-z0-9.-]*$ || ! "$size" =~ ^(30|100)$ ]]; then
    echo "Invalid model name or task count" >&2
    exit 2
fi
config="userland/data/models.d/$model.conf"
hash=$(sed -n 's/^sha256=//p' "$config")
if [[ ! "$hash" =~ ^[a-f0-9]{64}$ ]]; then
    echo "Expected one pinned SHA-256 digest in $config" >&2
    exit 2
fi
mkdir -p "$out"
if [[ -n "$(ls -A -- "$out")" ]]; then
    echo "Output directory must be empty: $out" >&2
    exit 2
fi
work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos-eval.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
printf '%s  %s\n' "$hash" "$weights" | sha256sum -c -
disk="$work/disk.img"
cp --sparse=always "${MYOS_DISK:-disk.img}" "$disk"
bin_dir="${MYOS_THIRDPARTY:-/opt/myos-thirdparty}"
for variant in avx2 sse2; do
    mcopy -o -i "$disk" "$bin_dir/llama-myos-$variant.elf" "::/bin/llama-myos-$variant"
done
mcopy -o -i "$disk" "$weights" ::/var/models/eval.gguf
for mode in off on; do
    python3 tools/eval_llama_tasks.py "gen-$size" --grammar "$mode" --out "$out/$mode.cases.jsonl"
    mcopy -o -i "$disk" "$out/$mode.cases.jsonl" "::/tmp/$mode.jsonl"
done
timeout_s="${MYOS_EVAL_TIMEOUT:-10800}"
cpu=()
if [[ -n "${MYOS_EVAL_CPU:-}" ]]; then
    cpu=(--cpu "$MYOS_EVAL_CPU")
elif [[ "${MYOS_NO_KVM:-0}" != 0 || ! -r /dev/kvm || ! -w /dev/kvm ]]; then
    cpu=(--cpu max)
fi
python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" "${cpu[@]}" \
    --mem "${MYOS_EVAL_MEM:-4096}" --timeout "$timeout_s" --log "$out/serial.log" --quiet <<EOF
BOOT 60
CMD llama-myos --which-variant
CMD_T $timeout_s llama-myos --verify-grammar-batch /tmp/off.jsonl --model /var/models/eval.gguf --threads 1 --ctx 1024 > /tmp/off.out
CMD_T $timeout_s llama-myos --verify-grammar-batch /tmp/on.jsonl --model /var/models/eval.gguf --threads 1 --ctx 1024 > /tmp/on.out
POWEROFF 20
EOF
for mode in off on; do
    mcopy -o -i "$disk" "::/tmp/$mode.out" "$out/$mode.raw.jsonl"
done
for mode in off on; do
    python3 tools/eval_llama_tasks.py "score-$size" --cases "$out/$mode.cases.jsonl" \
        --outputs "$out/$mode.raw.jsonl" --evidence "$out/$mode.scored.jsonl"
done
