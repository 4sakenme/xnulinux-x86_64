#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Convert BaseSystem.dmg into a raw GPT + HFS+ disk image (build/tahoe-x86_64.img) via dmg2img.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BASESYSTEM_DMG="${BASESYSTEM_DMG:-/home/kuro/hackintosh/com.apple.recovery.boot/BaseSystem.dmg}"
OUT="${1:-$ROOT/build/tahoe-x86_64.img}"

[ -f "$BASESYSTEM_DMG" ] || { echo "Missing BaseSystem.dmg: $BASESYSTEM_DMG" >&2; exit 1; }
command -v dmg2img >/dev/null 2>&1 || { echo "Missing required tool: dmg2img" >&2; exit 1; }

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"

echo "=== Converting $BASESYSTEM_DMG -> $OUT ==="
dmg2img -i "$BASESYSTEM_DMG" -o "$OUT"

if command -v parted >/dev/null 2>&1; then
	parted -s "$OUT" unit s print || true
fi

echo "TAHOE_DISK_OK: $OUT ($(du -h "$OUT" | cut -f1))"
