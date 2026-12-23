#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# What build-xnu-x86_64.sh and build-kc-x86_64.sh take as given, from source and with no Apple binary or SDK:
#   build/toolchain/bin     cctools-port's ld64 and cctools as x86_64-apple-darwin20.4-*, MIG's migcom, unifdef and tcsh
#   build/puredarwin-xnu    PureDarwin at the revision build-kc-x86_64.sh uses: XNU, libdispatch's firehose, pthread,
#                           libplatform and AvailabilityVersions, and tools/mig/mig.sh
# Needs a C/C++ compiler, LLVM's llvm-config (LLVM_CONFIG= names another), autotools, bison, flex, unifdef and tcsh on
# the host. Run again, it keeps what is already built at the pinned revisions.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TC="$ROOT_DIR/build/toolchain"
SRC="$TC/src"
TRIPLE="x86_64-apple-darwin20.4"
JOBS="${JOBS:-$(nproc)}"
LLVM_CONFIG="${LLVM_CONFIG:-$(command -v llvm-config-21 || command -v llvm-config || true)}"

# The revisions macOS-DroidVM's Linux toolchain builds for upstream's arm64 kernel (compat/xnu-linux/linux/sources.json)
CCTOOLS_URL="https://github.com/tpoechtrager/cctools-port"
CCTOOLS_REV="e101a6940dcb5988808a16626bc43851f00dc05f"
MIG_URL="https://github.com/markmentovai/bootstrap_cmds"
MIG_REV="f337e600741638896fb6056ce87c6479f74b89a3"
# The same PureDarwin as build-kc-x86_64.sh
PD_URL="https://github.com/AFK-surf/PureDarwin"
PD_REV="$(sed -n 's/^PD_REV="\(.*\)"$/\1/p' "$ROOT_DIR/scripts/x86_64/build-kc-x86_64.sh")"

for tool in cc c++ autoreconf make bison flex unifdef tcsh git; do
	command -v "$tool" >/dev/null || { echo "ERROR: $tool is not on PATH" >&2; exit 1; }
done
[ -n "$LLVM_CONFIG" ] || { echo "ERROR: no llvm-config (set LLVM_CONFIG)" >&2; exit 1; }
[ -n "$PD_REV" ] || { echo "ERROR: no PD_REV in build-kc-x86_64.sh" >&2; exit 1; }

fetch() {	# fetch URL REV DIR [SPARSE_PATH...]: DIR is a git checkout of REV, sparse when paths are given
	local url=$1 rev=$2 dir=$3; shift 3
	if [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" = "$rev" ]; then
		return
	fi
	rm -rf "$dir"
	git init -q "$dir"
	if [ $# -gt 0 ]; then
		git -C "$dir" sparse-checkout init --no-cone
		printf '%s\n' "$@" | git -C "$dir" sparse-checkout set --stdin
	fi
	git -C "$dir" fetch -q --depth 1 "$url" "$rev"
	git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
}

mkdir -p "$SRC" "$TC/bin"

# 1. MIG (migcom; build-xnu-x86_64.sh runs it through PureDarwin's mig.sh)
if [ "$(cat "$TC/.mig-rev" 2>/dev/null)" != "$MIG_REV" ]; then
	fetch "$MIG_URL" "$MIG_REV" "$SRC/bootstrap_cmds"
	(
		cd "$SRC/bootstrap_cmds"
		autoreconf --install >/dev/null
		./configure -q --prefix="$TC/mig"
		make -s -j"$JOBS"
		make -s install >/dev/null
	)
	migcom=$(find "$TC/mig" -type f -name migcom | head -1)
	[ -n "$migcom" ] || { echo "ERROR: bootstrap_cmds installed no migcom" >&2; exit 1; }
	ln -sf "$migcom" "$TC/bin/migcom"
	echo "$MIG_REV" > "$TC/.mig-rev"
fi

# 2. cctools-port: ld64, ar, nm, strip, lipo, libtool, ... named for the target triple
if [ "$(cat "$TC/.cctools-rev" 2>/dev/null)" != "$CCTOOLS_REV" ]; then
	fetch "$CCTOOLS_URL" "$CCTOOLS_REV" "$SRC/cctools-port"
	(
		cd "$SRC/cctools-port/cctools"
		./configure -q --prefix="$TC" --target="$TRIPLE" --disable-tapi-support --with-llvm-config="$LLVM_CONFIG"
		make -s -j"$JOBS"
		make -s install >/dev/null
	)
	echo "$CCTOOLS_REV" > "$TC/.cctools-rev"
fi

# 3. Host tools the XNU build looks for next to the others (SETUP/config/doconf is run with $TC_BIN/tcsh)
ln -sf "$(command -v unifdef)" "$TC/bin/unifdef"
ln -sf "$(command -v tcsh)" "$TC/bin/tcsh"

# 4. PureDarwin: what build-xnu-x86_64.sh compiles or includes (it resets src/Kernel/xnu with git before patching)
fetch "$PD_URL" "$PD_REV" "$ROOT_DIR/build/puredarwin-xnu" \
	/src/Kernel/xnu/ /src/Libraries/AvailabilityVersions/ /src/Libraries/libSystem/libdispatch/ \
	/src/Libraries/libSystem/pthread/ /src/Libraries/libSystem/libplatform/ /tools/mig/

for tool in unifdef migcom tcsh "$TRIPLE-ld" "$TRIPLE-strip" "$TRIPLE-lipo" "$TRIPLE-nm" "$TRIPLE-ar" "$TRIPLE-libtool" \
	"$TRIPLE-codesign_allocate" "$TRIPLE-nmedit"; do
	[ -x "$TC/bin/$tool" ] || { echo "ERROR: missing $TC/bin/$tool" >&2; exit 1; }
done
"$TC/bin/$TRIPLE-ld" -v 2>&1 | sed -n 1p
echo "TOOLCHAIN_OK: $TC/bin"
