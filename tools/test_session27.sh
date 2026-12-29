#!/bin/bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
cd "$(dirname "$0")/.."

FSCK_CMD="fsck.fat"
if [ -x "$HOME/.local/bin/fsck.fat" ]; then
    FSCK_CMD="$HOME/.local/bin/fsck.fat"
fi

# Use /var/tmp (ext4, sparse-friendly, large capacity) when available so 1.5GB file writes never fill /tmp tmpfs.
TMPBASE="${MYOS_BIG_TMPDIR:-/var/tmp}"
[ -d "$TMPBASE" ] && [ -w "$TMPBASE" ] || TMPBASE="/tmp"
WORKDIR=$(mktemp -d "${TMPBASE}/myos_s27.XXXXXX")
trap 'rm -rf "$WORKDIR"' EXIT

SRC_DISK="${MYOS_DISK:-disk.img}"
if [ ! -f "$SRC_DISK" ]; then
    echo "FAIL: $SRC_DISK missing"
    exit 1
fi

BIGDISK="$WORKDIR/fat32_4g.img"
cp --sparse=always "$SRC_DISK" "$BIGDISK"

BOOT_CMD="BOOT"
# Verify source disk is FAT32 (if invoked under MYOS_FS=fat16, build a dedicated 4GB FAT32 test disk)
FS_INFO=$(file -s "$BIGDISK" 2>/dev/null || true)
if ! echo "$FS_INFO" | grep -qi "FAT (32 bit)"; then
    BOOT_CMD="BOOT_SHELL"
    echo "[S27] Source disk is not FAT32; building dedicated 4GB FAT32 test disk..."
    truncate -s 4096M "$BIGDISK"
    mkfs.fat -F 32 -s 8 -n "MYOS32" "$BIGDISK" >/dev/null
    mmd -i "$BIGDISK" "::/bin" "::/sbin" "::/tmp" "::/dev" "::/etc" "::/proc" "::/home" "::/var" "::/var/lib" "::/var/log" "::/share" "::/usr" "::/usr/lib" >/dev/null
    mcopy -o -i "$BIGDISK" userland/init.elf "::/sbin/init"
    mcopy -o -i "$BIGDISK" userland/sh.elf "::/bin/sh.elf"
    mcopy -o -i "$BIGDISK" userland/poweroff.elf "::/bin/poweroff.elf"
    mcopy -o -i "$BIGDISK" userland/poweroff.elf "::/bin/poweroff"
    mcopy -o -i "$BIGDISK" userland/fat32test.elf "::/bin/fat32test.elf"
    mcopy -o -i "$BIGDISK" userland/fat32test.elf "::/bin/fat32test"
    mcopy -o -i "$BIGDISK" userland/fstest.elf "::/bin/fstest.elf"
    mcopy -o -i "$BIGDISK" userland/fstest.elf "::/bin/fstest"
    printf "respawn /dev/console /bin/sh.elf\n" > "$WORKDIR/init.conf"
    mcopy -o -i "$BIGDISK" "$WORKDIR/init.conf" "::/etc/init.conf"
fi

LOG1="$WORKDIR/s27_main.log"
echo "[S27] Running FAT32 leaks + 5,000-entry dir + 1.5GB write/read/checksum + 1GB seq read + poweroff..."
python3 tools/vm_expect.py --disk "$BIGDISK" --mem 256 --log "$LOG1" --quiet --timeout 420 <<EOF
${BOOT_CMD} 60
CMD_T 60 fat32test leaks
CMD_T 60 fat32test edges
CMD_T 180 fat32test dir5000
CMD_T 300 fat32test bigfile 1536
CMD_T 180 fat32test seq1g
POWEROFF 30
EOF
tr -d '\r' < "$LOG1" > "${LOG1}.tmp" && mv "${LOG1}.tmp" "$LOG1"

grep -q "\[fat\] Mounted FAT32" "$LOG1" || { echo "FAIL: S27 kernel did not mount FAT32"; tail -n 60 "$LOG1"; exit 1; }
grep -q "FAT32_LEAKS_OK" "$LOG1" || { echo "FAIL: S27 fat32test leaks failed"; tail -n 60 "$LOG1"; exit 1; }
grep -q "FAT32_EDGES_OK" "$LOG1" || { echo "FAIL: S27 fat32test edges failed"; tail -n 60 "$LOG1"; exit 1; }
grep -q "FAT32_DIR5000_OK count=5000" "$LOG1" || { echo "FAIL: S27 fat32test dir5000 failed"; tail -n 60 "$LOG1"; exit 1; }
grep -q "FAT32_BIGFILE_OK mb=1536 bytes=1610612736" "$LOG1" || { echo "FAIL: S27 fat32test bigfile 1536 failed"; tail -n 60 "$LOG1"; exit 1; }
grep -q "FAT32_SEQ1G_OK mb=1024" "$LOG1" || { echo "FAIL: S27 fat32test seq1g failed"; tail -n 60 "$LOG1"; exit 1; }

# Verify zero bcache thrashing during 1GB sequential read (evict_delta must be <= 64 blocks)
EVICT_DELTA=$(grep "FAT32_SEQ1G_OK" "$LOG1" | sed -n 's/.*evict_delta=\([0-9]*\).*/\1/p' | head -n 1)
BYPASS_DELTA=$(grep "FAT32_SEQ1G_OK" "$LOG1" | sed -n 's/.*bypass_delta=\([0-9]*\).*/\1/p' | head -n 1)
if [ -z "$EVICT_DELTA" ] || [ "$EVICT_DELTA" -gt 64 ]; then
    echo "FAIL: S27 bcache thrashed during 1GB sequential read (evict_delta=${EVICT_DELTA:-missing})"
    grep "FAT32_" "$LOG1"
    exit 1
fi
if [ -z "$BYPASS_DELTA" ] || [ "$BYPASS_DELTA" -lt 1000000 ]; then
    echo "FAIL: S27 streaming bypass did not engage on 1GB sequential read (bypass_delta=${BYPASS_DELTA:-missing})"
    grep "FAT32_" "$LOG1"
    exit 1
fi

echo "[S27] Guest metrics:"
grep -E "Mounted FAT32|FAT32_" "$LOG1"

echo "[S27] Verifying post-poweroff 4GB FAT32 image with $FSCK_CMD -v -n..."
FSCK_OUT="$WORKDIR/fsck.log"
if ! "$FSCK_CMD" -v -n "$BIGDISK" > "$FSCK_OUT" 2>&1; then
    echo "FAIL: S27 fsck.fat reported errors on 4GB FAT32 disk after 1.5GB file + 5000-entry dir!"
    cat "$FSCK_OUT"
    exit 1
fi
echo "[S27] fsck.fat CLEAN:"
tail -n 15 "$FSCK_OUT"

# Persistence check after reboot: verify /tmp/big15g.bin still passes 1GB seq read
LOG2="$WORKDIR/s27_reboot.log"
echo "[S27] Reboot persistence check on same 4GB FAT32 disk..."
python3 tools/vm_expect.py --disk "$BIGDISK" --mem 256 --log "$LOG2" --quiet --timeout 180 <<EOF
${BOOT_CMD} 60
CMD_T 120 fat32test seq1g
POWEROFF 20
EOF
tr -d '\r' < "$LOG2" > "${LOG2}.tmp" && mv "${LOG2}.tmp" "$LOG2"
grep -q "FAT32_SEQ1G_OK mb=1024" "$LOG2" || { echo "FAIL: S27 reboot seq1g persistence failed"; tail -n 40 "$LOG2"; exit 1; }
echo "[S27] Reboot seq1g OK: $(grep 'FAT32_SEQ1G_OK' "$LOG2" | head -n 1)"

# Optional TCG 1GB sequential benchmark when MYOS_FAT32_BENCH_TCG=1
if [ "${MYOS_FAT32_BENCH_TCG:-0}" = "1" ]; then
    LOG_TCG="$WORKDIR/s27_tcg.log"
    echo "[S27] Running 1GB sequential read benchmark under QEMU TCG (--no-kvm)..."
    python3 tools/vm_expect.py --disk "$BIGDISK" --mem 256 --no-kvm --log "$LOG_TCG" --quiet --timeout 300 <<EOF
${BOOT_CMD} 90
CMD_T 240 fat32test seq1g
POWEROFF 30
EOF
    tr -d '\r' < "$LOG_TCG" > "${LOG_TCG}.tmp" && mv "${LOG_TCG}.tmp" "$LOG_TCG"
    grep -q "FAT32_SEQ1G_OK mb=1024" "$LOG_TCG" || { echo "FAIL: S27 TCG seq1g failed"; tail -n 40 "$LOG_TCG"; exit 1; }
    echo "[S27] TCG seq1g OK: $(grep 'FAT32_SEQ1G_OK' "$LOG_TCG" | head -n 1)"
fi

# Verify 64KB clusters (128 sectors/cluster) on a 4GB FAT32 volume
DISK64K="$WORKDIR/fat32_64k.img"
truncate -s 4096M "$DISK64K"
mkfs.fat -F 32 -s 128 -n "MYOS64K" "$DISK64K" >/dev/null
mmd -i "$DISK64K" "::/bin" "::/sbin" "::/tmp" "::/dev" "::/etc" "::/proc" "::/home" >/dev/null
mcopy -o -i "$DISK64K" userland/init.elf "::/sbin/init"
mcopy -o -i "$DISK64K" userland/sh.elf "::/bin/sh.elf"
mcopy -o -i "$DISK64K" userland/poweroff.elf "::/bin/poweroff.elf"
mcopy -o -i "$DISK64K" userland/poweroff.elf "::/bin/poweroff"
mcopy -o -i "$DISK64K" userland/fstest.elf "::/bin/fstest.elf"
mcopy -o -i "$DISK64K" userland/fstest.elf "::/bin/fstest"
mcopy -o -i "$DISK64K" userland/fat32test.elf "::/bin/fat32test.elf"
mcopy -o -i "$DISK64K" userland/fat32test.elf "::/bin/fat32test"
printf "respawn /dev/console /bin/sh.elf\n" > "$WORKDIR/init64k.conf"
mcopy -o -i "$DISK64K" "$WORKDIR/init64k.conf" "::/etc/init.conf"

LOG64K="$WORKDIR/s27_64k.log"
echo "[S27] Verifying 64KB-cluster (128 sec/cluster) FAT32 volume..."
python3 tools/vm_expect.py --disk "$DISK64K" --mem 256 --log "$LOG64K" --quiet --timeout 120 <<'EOF'
BOOT_SHELL 60
CMD_T 60 fstest
CMD_T 60 fat32test leaks
POWEROFF 20
EOF
tr -d '\r' < "$LOG64K" > "${LOG64K}.tmp" && mv "${LOG64K}.tmp" "$LOG64K"
grep -q "\[fat\] Mounted FAT32" "$LOG64K" || { echo "FAIL: S27 64KB cluster FAT32 did not mount"; tail -n 40 "$LOG64K"; exit 1; }
grep -q "\[fstest\] ALL FSTESTS COMPLETED" "$LOG64K" || { echo "FAIL: S27 64KB cluster fstest failed"; tail -n 40 "$LOG64K"; exit 1; }
grep -q "FAT32_LEAKS_OK" "$LOG64K" || { echo "FAIL: S27 64KB cluster leaks failed"; tail -n 40 "$LOG64K"; exit 1; }
"$FSCK_CMD" -v -n "$DISK64K" >/dev/null 2>&1 || { echo "FAIL: S27 64KB cluster fsck.fat failed"; exit 1; }
echo "[S27] 64KB-cluster FAT32 + fsck.fat CLEAN!"

echo "[PASS] Session 27 FAT32 big-file, 5,000-entry dir, 64KB clusters, throughput & integrity verified!"
