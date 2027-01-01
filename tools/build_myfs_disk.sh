#!/bin/bash
# A disk image that starts MyOS from MyFS, through BIOS and UEFI, with the files of disk.img.
# Usage: build_myfs_disk.sh OUTPUT [SIZE-IN-MB] [OPTIONS of myos-install]
set -e
cd "$(dirname "$0")/.."
OUT=$1; MB=${2:-4096}; shift; shift || true
TMP=$(mktemp -d "${MYOS_TMPDIR:-/var/tmp}/myfs_disk.XXXXXX"); trap 'rm -rf "$TMP"' EXIT
bash tools/build_boot.sh "$TMP/boot"
gcc -D_GNU_SOURCE -DMYFS_HOST -std=gnu11 -O2 -Wall -Wextra userland/myos-install.c src/myfs/*.c -o "$TMP/install"
mkdir "$TMP/files"
mcopy -s -m -n -i "${MYOS_DISK:-disk.img}" ::/ "$TMP/files/"
mkdir -p "$TMP/files/boot"
cp "$TMP"/boot/* "$TMP/files/boot/"
rm -f "$OUT"
truncate -s "${MB}M" "$OUT"
"$TMP/install" -y "$@" --from "$TMP/files" --boot "$TMP/boot" "$OUT"
