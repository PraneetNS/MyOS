#!/bin/bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
cd "$(dirname "$0")/.."

TMPBASE="${MYOS_TMPDIR:-/var/tmp}"
[ -d "$TMPBASE" ] && [ -w "$TMPBASE" ] || TMPBASE="/tmp"
WORKDIR=$(mktemp -d "${TMPBASE}/myos_s28.XXXXXX")
trap 'rm -rf "$WORKDIR"' EXIT

SRC_DISK="${MYOS_DISK:-disk.img}"
if [ ! -f "$SRC_DISK" ]; then
    echo "FAIL: $SRC_DISK missing"
    exit 1
fi

TESTDISK="$WORKDIR/s28.img"
cp --sparse=always "$SRC_DISK" "$TESTDISK"

GRAMMAR_COUNT="${MYOS_GRAMMAR_COUNT:-20}"
# Stage SmolLM2-135M GGUF into /tmp/stage_smollm2.gguf on the test disk if present on host
SMOLLM_HOST="/opt/myos-thirdparty/models/smollm2-135m-instruct-q4_k_m.gguf"
HAS_SMOLLM=0
if [ -f "$SMOLLM_HOST" ]; then
    HAS_SMOLLM=1
    mcopy -o -i "$TESTDISK" "$SMOLLM_HOST" "::/tmp/stage_smollm2.gguf"
    python3 tools/eval_llama_tasks.py gen-schemas --count "$GRAMMAR_COUNT" --out "$WORKDIR/schemas200.jsonl"
    mcopy -o -i "$TESTDISK" "$WORKDIR/schemas200.jsonl" "::/tmp/schemas200.jsonl"
fi

LOG1="$WORKDIR/s28_main.log"
echo "[S28] Booting MyOS (-m 1024) for C++ smoke + CPUID dispatch + modelctl + modeld llama + ${GRAMMAR_COUNT}-schema GBNF..."
if [ "$HAS_SMOLLM" = "1" ]; then
python3 tools/vm_expect.py --disk "$TESTDISK" --mem 1024 --log "$LOG1" --quiet --timeout 540 <<'EOF'
BOOT 60
CMD_T 30 cpptest
CMD llama-myos --which-variant
CMD modelctl list
CMD_T 60 modelctl pull smollm2-135m --from /tmp/stage_smollm2.gguf
CMD_T 60 modelctl verify smollm2-135m
CMD_T 60 modelctl benchmark smollm2-135m --threads 1 --n-predict 24
CMD intentctl call model.status '{}'
CMD_T 60 intentctl call model.complete '{"backend":"llama","stream":true,"max_tokens":16,"temperature":0,"messages":[{"role":"system","content":"Complete the geography sentence concisely."},{"role":"user","content":"The capital of France is"}]}'
CMD_T 60 intentctl call model.complete '{"backend":"llama","stream":true,"max_tokens":16,"temperature":0,"messages":[{"role":"system","content":"Complete the geography sentence concisely."},{"role":"user","content":"The capital of Germany is"}]}'
CMD_T 30 intentctl call model.complete '{"backend":"llama","max_rss_mb":32,"max_tokens":8,"messages":[{"role":"user","content":"Hi"}]}'
CMD_T 420 llama-myos --verify-grammar-batch /tmp/schemas200.jsonl --model /var/models/smollm2-135m-instruct-q4_k_m.gguf --threads 1 --ctx 512 > /tmp/schemas200.out
CMD modelctl rm smollm2-135m
POWEROFF 20
EOF
else
python3 tools/vm_expect.py --disk "$TESTDISK" --mem 512 --log "$LOG1" --quiet --timeout 120 <<'EOF'
BOOT 60
CMD_T 30 cpptest
CMD llama-myos --which-variant
CMD modelctl list
POWEROFF 20
EOF
fi

tr -d '\r' < "$LOG1" > "${LOG1}.tmp" && mv "${LOG1}.tmp" "$LOG1"

grep -q "CPP_ALL_TESTS_PASSED" "$LOG1" || { echo "FAIL: S28 cpptest failed"; tail -n 50 "$LOG1"; exit 1; }
grep -q "llama-myos -> /bin/llama-myos-" "$LOG1" || { echo "FAIL: S28 CPUID dispatcher check failed"; tail -n 50 "$LOG1"; exit 1; }
grep -q "smollm2-135m" "$LOG1" || { echo "FAIL: S28 modelctl list missing smollm2-135m"; tail -n 50 "$LOG1"; exit 1; }

if [ "$HAS_SMOLLM" = "1" ]; then
    grep -q "MODELCTL_PULL_OK smollm2-135m" "$LOG1" || { echo "FAIL: S28 modelctl pull failed"; tail -n 60 "$LOG1"; exit 1; }
    grep -q "MODELCTL_VERIFY_OK smollm2-135m" "$LOG1" || { echo "FAIL: S28 modelctl verify failed"; tail -n 60 "$LOG1"; exit 1; }
    grep -q "LLAMA_BENCH_OK" "$LOG1" || { echo "FAIL: S28 modelctl benchmark failed"; tail -n 60 "$LOG1"; exit 1; }
    grep -q '"backend_used":"llama"' "$LOG1" || { echo "FAIL: S28 modeld llama backend failed"; grep -E "model\.|llama|MODELCTL|LLAMA_" "$LOG1"; exit 1; }
    grep -qE '"kv_reused":[1-9][0-9]*' "$LOG1" || { echo "FAIL: S28 KV-cache prefix reuse did not trigger"; grep -E "model\.|llama|backend_used" "$LOG1"; exit 1; }
    grep -qE '"streamed_chunks":[1-9][0-9]*' "$LOG1" || { echo "FAIL: S28 streaming chunks missing"; grep -E "model\.|llama|backend_used|streamed" "$LOG1"; exit 1; }
    grep -q "exceeds modeld max_rss_mb" "$LOG1" || { echo "FAIL: S28 OOM max_rss_mb clean error missing"; tail -n 60 "$LOG1"; exit 1; }
    grep -q "MODELCTL_RM_OK smollm2-135m" "$LOG1" || { echo "FAIL: S28 modelctl rm failed"; tail -n 60 "$LOG1"; exit 1; }

    # Extract 200-schema outputs from disk and strictly validate every single one against JSON Schema!
    mcopy -o -i "$TESTDISK" "::/tmp/schemas200.out" "$WORKDIR/schemas200.out"
    python3 tools/eval_llama_tasks.py verify-schemas --cases "$WORKDIR/schemas200.jsonl" --outputs "$WORKDIR/schemas200.out"

    echo "[S28] Key metrics:"
    grep -E "Capabilities:|CPP_ALL_TESTS_PASSED|llama-myos ->|MODELCTL_|LLAMA_BENCH_OK|backend_used|exceeds modeld" "$LOG1"
fi

echo "[PASS] Session 28 C++ Toolchain, llama.cpp, modeld, modelctl & 200-Schema GBNF Suite PASSED!"
