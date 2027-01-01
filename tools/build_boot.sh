#!/bin/bash
# Kernel and boot loader as myos-install needs them. Usage: build_boot.sh OUTPUT-FOLDER
# Needs grub-pc-bin, and grub-efi-amd64-bin for computers with UEFI.
set -e
cd "$(dirname "$0")/.."
OUT=$1
mkdir -p "$OUT"
cp isodir/boot/myos.bin "$OUT/myos.bin"
cp /usr/lib/grub/i386-pc/boot.img "$OUT/boot.img"
COMMON="part_gpt fat normal configfile multiboot2 boot all_video echo test reboot halt"
# BIOS: the second partition of the disk that it was started from
grub-mkimage -O i386-pc -p '(,gpt2)/boot/grub' -o "$OUT/core.img" biosdisk $COMMON
# UEFI: the partition that the firmware took it from
if [ ! -d /usr/lib/grub/x86_64-efi ]; then
    echo "grub-efi-amd64-bin is missing: what is installed will start through BIOS only" >&2
    exit 0
fi
grub-mkimage -O x86_64-efi -p /boot/grub -o "$OUT/bootx64.efi" $COMMON
