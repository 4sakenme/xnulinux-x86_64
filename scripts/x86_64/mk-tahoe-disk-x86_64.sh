#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Convert macOS 26 Tahoe's Recovery BaseSystem.dmg into a raw GPT + HFS+ disk image (build/tahoe-x86_64.img) via
# dmg2img. The image stays local: it holds Apple software and is never committed.
#
# usage: BASESYSTEM_DMG=/path/to/BaseSystem.dmg bash scripts/x86_64/mk-tahoe-disk-x86_64.sh [OUT]
#
# To get BaseSystem.dmg on Linux, use OpenCore's macrecovery.py (acidanthera/OpenCorePkg, Utilities/macrecovery),
# which downloads it from Apple's recovery server:
#   python3 macrecovery.py -b Mac-CFF7D910A743CAAF -m 00000000000000000 -os latest -o DIR download
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${1:-$ROOT/build/tahoe-x86_64.img}"

if [ -z "${BASESYSTEM_DMG:-}" ] || [ ! -f "$BASESYSTEM_DMG" ]; then
	echo "Set BASESYSTEM_DMG to Tahoe's Recovery BaseSystem.dmg${BASESYSTEM_DMG:+ (not found: $BASESYSTEM_DMG)}." >&2
	echo "See the comment at the top of this script for how to download it." >&2
	exit 1
fi
command -v dmg2img >/dev/null 2>&1 || { echo "Missing dmg2img (Debian/Ubuntu: apt install dmg2img)" >&2; exit 1; }

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"

echo "=== Converting $BASESYSTEM_DMG -> $OUT ==="
dmg2img -i "$BASESYSTEM_DMG" -o "$OUT"

if command -v parted >/dev/null 2>&1; then
	parted -s "$OUT" unit s print || true
fi

echo "TAHOE_DISK_OK: $OUT ($(du -h "$OUT" | cut -f1))"
