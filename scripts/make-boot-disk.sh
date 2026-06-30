#!/usr/bin/env bash
# Build a bootable GPT disk image with an EFI System Partition (FAT) containing a
# tiny UEFI application at \EFI\BOOT\BOOTX64.EFI. Boot it with:
#
#   tinyvmm --kernel hypervisor-fw --disk boot.img
#
# where hypervisor-fw is a PVH firmware (e.g. cloud-hypervisor's rust-hypervisor-
# firmware). The firmware enumerates the storage device, reads the GPT, mounts
# the ESP, loads BOOTX64.EFI and runs it, which prints "EFI OK" over serial.
# Note: tinyvmm now exposes disks as virtio-scsi, so a virtio-blk-only firmware
# will not find this image; use a virtio-scsi-aware payload.
#
# Requires: dosfstools (mkfs.fat), mtools (mmd/mcopy), gdisk (sgdisk), python3.
set -euo pipefail

OUT="${1:-boot.img}"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

ESP_MIB=48
PART_START=2048

python3 "$HERE/make-efi-app.py" "$WORK/BOOTX64.EFI" "EFI OK" >/dev/null

# FAT-formatted EFI System Partition.
dd if=/dev/zero of="$WORK/esp.img" bs=1M count="$ESP_MIB" status=none
mkfs.fat -F 16 -n ESP "$WORK/esp.img" >/dev/null
mmd -i "$WORK/esp.img" ::/EFI ::/EFI/BOOT
mcopy -i "$WORK/esp.img" "$WORK/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI

# GPT disk: protective MBR + GPT, one EF00 (EFI System) partition holding the ESP.
ESP_SECTORS=$((ESP_MIB * 1024 * 1024 / 512))
TOTAL=$((PART_START + ESP_SECTORS + 2048))
dd if=/dev/zero of="$OUT" bs=512 count="$TOTAL" status=none
sgdisk -n "1:${PART_START}:+${ESP_MIB}M" -t 1:EF00 -c 1:"EFI System" "$OUT" >/dev/null
dd if="$WORK/esp.img" of="$OUT" bs=512 seek="$PART_START" conv=notrunc status=none

echo "wrote $OUT (bootable GPT/ESP disk with \\EFI\\BOOT\\BOOTX64.EFI)"
