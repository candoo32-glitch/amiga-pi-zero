#!/usr/bin/env bash
set -euo pipefail

project_dir="$(cd "$(dirname "$0")/.." && pwd)"
circle_source="${CIRCLE_SOURCE:-$(dirname "$project_dir")/circle-upstream}"
circle_build="${CIRCLE_ZERO2_BUILD:-$project_dir/.build-tmp/circle-zero2-src}"
tmp_dir="${TMPDIR:-$project_dir/.build-tmp/pi-zero2-tmp}"

if [[ ! -f "$circle_source/Rules.mk" ]]; then
  echo "Circle source not found: $circle_source (set CIRCLE_SOURCE)" >&2
  exit 1
fi
mkdir -p "$tmp_dir" "$(dirname "$circle_build")"
if [[ ! -f "$circle_build/Rules.mk" ]]; then
  cp -a "$circle_source" "$circle_build"
fi

# Multi-core is enabled only in this isolated Circle source/build copy.
sed -i 's|^//#define ARM_ALLOW_MULTI_CORE$|#define ARM_ALLOW_MULTI_CORE|' \
  "$circle_build/include/circle/sysconfig.h"
sed -i 's|^RASPPI = 1$|RASPPI = 3|' "$circle_build/Config.mk"

# Never build RASPPI=3 libraries in the shared Circle source tree: its object
# and archive names are not configuration-specific. Build an isolated copy.
(
  cd "$circle_build"
  ./makeall --nosample clean RASPPI=3
  TMPDIR="$tmp_dir" ./makeall --nosample RASPPI=3
  for dir in addon/wlan addon/fatfs addon/SDCard; do
    TMPDIR="$tmp_dir" make -C "$dir" RASPPI=3
  done
  TMPDIR="$tmp_dir" make -C addon/wlan/hostap/wpa_supplicant \
    -f Makefile.circle clean RASPPI=3
  TMPDIR="$tmp_dir" make -C addon/wlan/hostap/wpa_supplicant \
    -f Makefile.circle -j2 RASPPI=3
)

TMPDIR="$tmp_dir" make -C "$project_dir/emulator" AMIGA_TARGET=zero2 -j2
make -C "$project_dir/emulator/pi-zero2" \
  CIRCLEHOME="$circle_build" clean
TMPDIR="$tmp_dir" make -C "$project_dir/emulator/pi-zero2" \
  CIRCLEHOME="$circle_build" -j2

echo "Built isolated Zero 2 W 32-bit app: $project_dir/emulator/pi-zero2/kernel8-32.img"
echo "Built isolated 030-capable emulator core: $project_dir/emulator/build-zero2/libamiga-core.a"
echo "This is a build only; no SD card or hardware was modified."
