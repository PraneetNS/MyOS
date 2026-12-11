#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

work=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myos_xsave.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
log="${MYOS_XSAVE_LOG:-$work/serial.log}"
disk="$work/disk.img"
cp --sparse=always "${MYOS_DISK:-disk.img}" "$disk"
mcopy -o -i "$disk" userland/xsavetest.elf ::/bin/xsavetest.elf

objdump -d --no-show-raw-insn "${MYOS_KERNEL_BIN:-isodir/boot/myos.bin}" > "$work/kernel.dis"
vector_ops=$(awk '$1 ~ /^[a-f0-9]+:$/ && $2 ~ /^v/ && $2 !~ /^ver[wr]$/ {print}' "$work/kernel.dis")
if [[ -n "$vector_ops" ]]; then
    printf 'XSAVE_FAIL kernel contains AVX instructions\n%s\n' "$vector_ops" >&2
    exit 1
fi
echo "XSAVE_KERNEL_NO_AVX"

cpu=host
if [[ "${MYOS_NO_KVM:-0}" != 0 || ! -r /dev/kvm || ! -w /dev/kvm ]] ||
        ! grep -qw avx2 /proc/cpuinfo; then
    export MYOS_NO_KVM=1
    cpu=max
fi

python3 tools/vm_expect.py --disk "$disk" --iso "${MYOS_ISO:-myos.iso}" --cpu "$cpu" --log "$log" --quiet --timeout 180 <<'EOF'
BOOT 60
CMD_T 180 /bin/xsavetest.elf
POWEROFF 20
EOF
grep -E 'XSAVE_(CPU|THREAD|CLONE|SIGNAL|FORK|EXEC|ALL|FAIL)' "$log"
grep -q 'XSAVE_ALL_TESTS_PASSED' "$log"
