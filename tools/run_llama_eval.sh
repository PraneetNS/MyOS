#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

cleanup_eval_disk() {
    result=$?
    if [[ "$result" == 0 ]]; then
        rm -rf -- "$work"
    else
        printf 'Preserved guest disk after runner failure: %s\n' "$disk" >&2
    fi
}

run_eval() {
    if [[ "$#" -lt 4 || "$#" -gt 5 ]]; then
        echo "Usage: bash tools/run_llama_eval.sh MODEL_NAME GGUF_FILE 30|100 OUTPUT_DIR [off|on|both]" >&2
        exit 2
    fi
    local model=$1 weights=$2 size=$3 out=$4
    local mode variant hash bin_dir timeout_s
    local -a modes cpu=()
    case "${5:-both}" in
        off|on) modes=("$5");;
        both) modes=(off on);;
        *) echo "Invalid grammar mode" >&2; exit 2;;
    esac
    if [[ ! "$model" =~ ^[a-z0-9][a-z0-9.-]*$ || ! "$size" =~ ^(30|100)$ ]]; then
        echo "Invalid model name or task count" >&2
        exit 2
    fi
    local config="userland/data/models.d/$model.conf"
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
    printf '%s  %s\n' "$hash" "$weights" | sha256sum -c -
    work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos-eval.XXXXXX")
    disk="$work/disk.img"
    trap cleanup_eval_disk EXIT
    cp --sparse=always "${MYOS_DISK:-disk.img}" "$disk"
    bin_dir="${MYOS_THIRDPARTY_DIR:-/opt/myos-thirdparty}"
    for variant in avx2 sse2; do
        mcopy -o -i "$disk" "$bin_dir/llama-myos-$variant.elf" "::/bin/llama-myos-$variant"
    done
    mcopy -o -i "$disk" "$weights" ::/var/models/eval.gguf
    timeout_s="${MYOS_EVAL_TIMEOUT:-10800}"
    if [[ -n "${MYOS_EVAL_CPU:-}" ]]; then
        cpu=(--cpu "$MYOS_EVAL_CPU")
    elif [[ "${MYOS_NO_KVM:-0}" != 0 || ! -r /dev/kvm || ! -w /dev/kvm ]]; then
        cpu=(--cpu max)
    fi

    for mode in "${modes[@]}"; do
        python3 tools/eval_llama_tasks.py "gen-$size" --grammar "$mode" --out "$out/$mode.cases.jsonl"
        mcopy -o -i "$disk" "$out/$mode.cases.jsonl" "::/tmp/$mode.jsonl"
        python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" "${cpu[@]}" \
            --mem "${MYOS_EVAL_MEM:-4096}" --timeout "$timeout_s" --log "$out/$mode.serial.log" --quiet <<EOF
BOOT 60
CMD llama-myos --which-variant
CMD_T $timeout_s llama-myos --verify-grammar-batch /tmp/$mode.jsonl --model /var/models/eval.gguf --threads 1 --ctx 1024 > /tmp/$mode.out
POWEROFF 20
EOF
        mcopy -o -i "$disk" "::/tmp/$mode.out" "$out/$mode.raw.jsonl"
        python3 tools/eval_llama_tasks.py "score-$size" --cases "$out/$mode.cases.jsonl" \
            --outputs "$out/$mode.raw.jsonl" --evidence "$out/$mode.scored.jsonl"
    done
}

run_eval "$@"
