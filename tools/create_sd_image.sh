#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 1 ]]; then
  echo "Usage: $0 OUTPUT.img (set INITIAL_APP_IMAGE, KICKSTART_ROM, and WPA_CONFIG to seed an emulator trial)" >&2
  exit 2
fi

project_dir="$(cd "$(dirname "$0")/.." && pwd)"
boot_assets_dir="${BOOT_ASSETS_DIR:-$project_dir/boot-assets-current}"
wpa_config="${WPA_CONFIG:-$boot_assets_dir/wpa_supplicant.conf.example}"
initial_app_image="${INITIAL_APP_IMAGE:-}"
kickstart_rom="${KICKSTART_ROM:-}"
output="$(realpath -m "$1")"
mkdir -p "$(dirname "$output")"
image_size=$((513 * 1024 * 1024))
partition_sectors=$((512 * 1024 * 1024 / 512))
mount_dir="$(mktemp -d)"
loop_device=""
cleanup() {
  if mountpoint -q "$mount_dir"; then sudo umount "$mount_dir"; fi
  if [[ -n "$loop_device" ]]; then sudo losetup -d "$loop_device" || true; fi
  rmdir "$mount_dir" 2>/dev/null || true
}
trap cleanup EXIT

if [[ ! -f "$wpa_config" ]]; then
  echo "Wi-Fi config not found: $wpa_config" >&2
  exit 1
fi
if [[ -n "$initial_app_image" ]]; then
  if [[ ! -f "$initial_app_image" ]]; then
    echo "Initial app image not found: $initial_app_image" >&2
    exit 1
  fi
  app_size="$(stat -c %s "$initial_app_image")"
  if (( app_size == 0 || app_size > 16 * 1024 * 1024 )); then
    echo "Initial app image must be between 1 byte and 16 MiB" >&2
    exit 1
  fi
fi
if [[ -n "$kickstart_rom" ]]; then
  if [[ ! -f "$kickstart_rom" ]]; then
    echo "Kickstart ROM not found: $kickstart_rom" >&2
    exit 1
  fi
  rom_size="$(stat -c %s "$kickstart_rom")"
  if (( rom_size != 256 * 1024 && rom_size != 512 * 1024 )); then
    echo "Kickstart ROM must be 256 or 512 KiB" >&2
    exit 1
  fi
fi

rm -f "$output"
truncate -s "$image_size" "$output"
printf 'label: dos\nunit: sectors\nstart=2048,size=%s,type=c,bootable\n' "$partition_sectors" | sfdisk "$output" >/dev/null
loop_device="$(sudo losetup --find --show --partscan "$output")"
sudo udevadm settle
sudo mkfs.vfat -F 32 -n AMIGAZERO "${loop_device}p1" >/dev/null
sudo mount "${loop_device}p1" "$mount_dir"
for file in bootcode.bin start.elf fixup.dat bcm2708-rpi-zero.dtb \
	 bcm2708-rpi-zero-w.dtb config.txt; do
  sudo install -m 0644 "$boot_assets_dir/$file" "$mount_dir/$file"
done
sudo install -m 0600 "$wpa_config" \
  "$mount_dir/wpa_supplicant.conf"
sudo mkdir -p "$mount_dir/firmware"
for file in brcmfmac43430-sdio.bin brcmfmac43430-sdio.txt brcmfmac43430-sdio.clm_blob; do
  sudo install -m 0644 "$boot_assets_dir/firmware/$file" "$mount_dir/firmware/$file"
done
sudo install -m 0644 "$project_dir/bootloader/kernel.img" "$mount_dir/kernel.img"
sudo install -m 0644 "$project_dir/bootloader/kernel.img" "$mount_dir/LOADER_A.IMG"
sudo install -m 0644 "$project_dir/bootloader/kernel.img" "$mount_dir/LOADER_B.IMG"
sudo tee "$mount_dir/config.txt" >/dev/null <<'EOF'
arm_64bit=0
kernel=LOADER_A.IMG
enable_uart=1
disable_splash=1
EOF
sudo tee "$mount_dir/tryboot.txt" >/dev/null <<'EOF'
arm_64bit=0
kernel=LOADER_B.IMG
cmdline=loader-trial.txt
enable_uart=1
disable_splash=1
EOF
sudo tee "$mount_dir/loader-trial.txt" >/dev/null <<'EOF'
amiga_loader_trial=1
EOF
if [[ -n "$initial_app_image" ]]; then
  sudo install -m 0644 "$initial_app_image" "$mount_dir/SLOT_A.IMG"
  sudo python3 - "$mount_dir/SLOT_A.IMG" "$mount_dir/BOOT0.DAT" <<'PY'
import pathlib
import struct
import sys
import zlib

app_path, state_path = map(pathlib.Path, sys.argv[1:])
app_crc = zlib.crc32(app_path.read_bytes()) & 0xffffffff
prefix = struct.pack("<7I", 0x31425341, 1, 1, 0, 0, app_crc, 0)
record = prefix + struct.pack("<I", zlib.crc32(prefix) & 0xffffffff)
state_path.write_bytes(record)
PY
fi
if [[ -n "$kickstart_rom" ]]; then
  sudo install -m 0644 "$kickstart_rom" "$mount_dir/KICK.ROM"
fi
sync
sudo umount "$mount_dir"
sudo losetup -d "$loop_device"
loop_device=""
if [[ -n "$initial_app_image" ]]; then
  echo "Created $output with recovery bootloader, an A/B trial emulator image, and configured Wi-Fi."
else
  echo "Created $output with Zero and Zero W device trees, Zero W WLAN firmware, and configured Wi-Fi."
fi
