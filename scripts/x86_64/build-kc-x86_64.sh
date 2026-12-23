#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build PureDarwin/xnulinux x86_64 kernel collection (build/kc-x86_64.bin) with no Apple binaries.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PD_URL="https://github.com/AFK-surf/PureDarwin"
PD_REV="b3b4b2812fdd1c5c251dc3089b5a1a9e00d29970"
MBEDTLS_URL="https://github.com/Mbed-TLS/mbedtls"
MBEDTLS_REV="$(sed -n 's/^MBEDTLS_REV=//p' "$ROOT_DIR/kexts/free/corecrypto/mbedtls.rev")"

W="$ROOT_DIR/build/free-kc-x86_64"
S="$W/src"
O="$W/obj"
F="$ROOT_DIR/kexts/free"
OUT="${OUT:-$ROOT_DIR/build/kc-x86_64.bin}"

export PATH="$ROOT_DIR/build/toolchain/wrappers:$ROOT_DIR/build/toolchain/bin:$PATH"
export XNU_SRC_DIR="$ROOT_DIR/build/puredarwin-xnu/src/Kernel/xnu"
export XNU_OBJ_DIR="$ROOT_DIR/build/xnu-x86_64-obj/RELEASE_X86_64"
export KERNEL_FRAMEWORK="$ROOT_DIR/build/xnu-x86_64-dst/System/Library/Frameworks/Kernel.framework/Versions/A"
export NETINC="$ROOT_DIR/build/puredarwin-xnu/src/Libraries/AvailabilityVersions/include"
export C_RECIPE="bsd/RELEASE/bsd_init.o.json"
export CPP_RECIPE="iokit/RELEASE/IOPlatformExpert.cpo.json"

K="python3 $ROOT_DIR/scripts/free-kc/kcc.py --macos --cflag=-D__builtin_xnu_type_summary(x)=0 --cflag=-D__builtin_xnu_type_signature(x)=\"\""
mkdir -p "$S" "$O" "$O/specs"

fetch() {
	local url=$1 rev=$2 dir=$3; shift 3
	if [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" = "$rev" ]; then
		# same revision: only widen the sparse checkout (the objects are all there)
		if [ $# -gt 0 ]; then
			printf '%s\n' "$@" | git -C "$dir" sparse-checkout set --stdin
			git -C "$dir" checkout -q FETCH_HEAD 2>/dev/null || git -C "$dir" checkout -q "$rev"
		fi
		return
	fi
	rm -rf "$dir"
	git init -q "$dir"
	if [ $# -gt 0 ]; then
		git -C "$dir" sparse-checkout init --no-cone
		printf '%s\n' "$@" | git -C "$dir" sparse-checkout set --stdin
	fi
	git -C "$dir" fetch -q --depth 1 "$url" "$rev"
	git -C "$dir" checkout -q FETCH_HEAD
}

E_PATH="src/Kernel/Extensions"
fetch "$PD_URL" "$PD_REV" "$S/pd" \
	"/$E_PATH/IOStorageFamily/" "/$E_PATH/HFSEncodings/" "/$E_PATH/hfs/" \
	"/$E_PATH/IOHIDFamily/" "/$E_PATH/IOGraphicsFamily/" "/$E_PATH/IOUSBFamily/" \
	"/$E_PATH/GTrace/" "/$E_PATH/GMetric/" "/$E_PATH/IOPCIFamily/include/" \
	"/$E_PATH/IOACPIFamily/include/" "/$E_PATH/IONDRVSupport/" \
	"/$E_PATH/pthread/" "/$E_PATH/amfi/" "/src/Kernel/xnu/EXTERNAL_HEADERS/" \
	"/src/Libraries/libSystem/pthread/include/" "/src/Libraries/libSystem/pthread/private/"
fetch "$MBEDTLS_URL" "$MBEDTLS_REV" "$S/mbedtls" /include/ /library/
E="$S/pd/$E_PATH"

# Apple's open-source IONetworkingFamily (APSL), fetched here and not kept in the repository
NET_URL="https://github.com/apple-oss-distributions/IONetworkingFamily"
NET_REV="bb910e2b458939f6b1f53c0fa6907f258b431ea4"	# tag IONetworkingFamily-188
fetch "$NET_URL" "$NET_REV" "$S/net"
mkdir -p "$W/netinc/IOKit" "$W/shim-inc/sys" "$W/shim-inc/libkern"
ln -sfn "$S/net" "$W/netinc/IOKit/network"
ln -sf "$XNU_SRC_DIR/bsd/sys/tree.h" "$W/shim-inc/sys/tree.h"
ln -sf "$XNU_SRC_DIR/libkern/libkern/kxld.h" "$XNU_SRC_DIR/libkern/libkern/kxld_types.h" "$W/shim-inc/libkern/"
cat > "$W/shim-inc/math.h" <<'EOF'
#pragma once
#ifndef NAN
#define NAN __builtin_nanf("")
#endif
#ifndef isnan
#define isnan(x) __builtin_isnan(x)
#endif
EOF

# 1. corecrypto
C="$F/corecrypto"
(
	cd "$C"
	python3 "$ROOT_DIR/scripts/free-kc/kcc.py" "$O/corecrypto" \
		-I "$C" -I "$S/mbedtls/include" -I "$S/mbedtls/library" --after "$C/compat" \
		-D 'MBEDTLS_CONFIG_FILE="mbedtls_config_xnulinux.h"' \
		cc_kext.c cc_digest.c cc_aes.c cc_des.c cc_chachapoly.c cc_rsa.c \
		cc_platform.c cc_selftest.c \
		$(for f in $(sed -n 's/^MBEDTLS_SOURCES=//p' "$C/mbedtls.rev"); do echo "$S/mbedtls/library/$f"; done)
)

# 2. amfi
mkdir -p "$W/ce-inc"
ln -sfn "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/CoreEntitlements" "$W/ce-inc/CoreEntitlements"
(
	cd "$E/amfi"
	$K "$O/amfi" --kext-view -I "$F/compat/include" -I "$W/ce-inc" \
		--after "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS" \
		-D XNU_KERNEL_PRIVATE -D MACH_KERNEL_PRIVATE -D PRIVATE=1 \
		--cflag=-Wno-int-conversion --cflag=-Wno-implicit-function-declaration \
		amfi_kext_main.c amfi_entitlements.cpp
)

# 3. pthread
(
	cd "$E/pthread"
	$K "$O/pthread" --kext-view -I "$E/pthread/compat" -I "$E/pthread" \
		-I "$S/pd/src/Libraries/libSystem/pthread/include" \
		-I "$S/pd/src/Libraries/libSystem/pthread/private" \
		-D __PTHREAD_EXPOSE_INTERNALS__ -D PRIVATE=1 -D XNU_KERNEL_PRIVATE \
		-D MACH_KERNEL_PRIVATE -D PD_FORCE_LOCAL_STDATOMIC \
		--cflag=-Wno-int-conversion --cflag=-Wno-implicit-function-declaration \
		--cflag=-Wno-incompatible-library-redeclaration \
		--cflag="-include$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/stdatomic.h" \
		--cflag="-include$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/pd_pthread_sched.h" \
		kern_init.c kern_support.c kern_synch.c
)

# 4. IOStorageFamily, HFSEncodings, hfs, compat
(
	cd "$E/IOStorageFamily"
	$K "$O/IOStorageFamily" -I "$E/IOStorageFamily/include" --after "$NETINC" \
		--cflag=-D__OSMallocTag__=_OSMallocTag_ \
		--cflag="-include$F/compat/devfs-ready.h" *.cpp
)
(
	cd "$E/HFSEncodings"
	$K "$O/HFSEncodings" -I "$E/HFSEncodings" -I "$E/hfs/core" --after "$NETINC" *.c *.cpp
)

sed -e '/^extern int tsleep(void \*chan/d; /^extern int proc_is_forcing_hfs_case_sensitivity/d' \
	-e 's|^#if (TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR) // iOS (real hardware)|#if 0 // xnulinux: macOS settings|' \
	"$E/hfs/core/kext-config.h" > "$W/hfs-kext-config.h"
(
	cd "$E/hfs"
	$K "$O/hfs" --kext-view --drop-def CONFIG_PROTECT \
		-I "$E/hfs/shim" -I "$E/hfs/core" -I "$E/hfs/hfs_encodings" \
		-I "$E/IOStorageFamily/include" -I "$NETINC" \
		--cflag="-include$W/hfs-kext-config.h" core/*.c core/*.cpp
)

# IONetworkingFamily: IOKITSTATS only selects between two pointer-sized members of IOWorkLoop::ExpansionData (the
# Kernel.framework copy of OSKext.h it would pull in lacks OSKextAccount), __PRIVATE_SPI__ declares reserved slots 2-5
(
	cd "$S/net"
	$K "$O/IONetworkingFamily" --kext-view -I "$S/net" -I "$W/netinc" --after "$W/shim-inc" --after "$NETINC" \
		--drop-def IOKITSTATS -D IOKITSTATS=0 -D __PRIVATE_SPI__ \
		--cflag="-include$F/compat/ionet-compat.h" --cflag="-D__builtin_xnu_types_compatible(a,b)=1" *.cpp
)

# IOHIDFamily (PureDarwin open-source port of IOHIDFamily)
(
	cd "$E/IOHIDFamily"
	HID_SRCS=$(sed -n '/target_sources/,/^)/p' CMakeLists.txt | grep -E '^\s+IOHID(System|Family)/' | sed 's/^ *//')
	$K "$O/IOHIDFamily" --kext-view -I "$E/IOHIDFamily" -I "$E/IOHIDFamily/include" \
		-I "$E/IOHIDFamily/IOHIDFamily" -I "$E/IOHIDFamily/IOHIDSystem" \
		-I "$E/IOHIDFamily/IOHIDSystem/IOKit/hidsystem" -I "$E/IOHIDFamily/IOHIDSystem/IOHIDDescriptorParser" \
		--after "$W/shim-inc" --after "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS" --after "$NETINC" \
		--drop-def IOKITSTATS -D IOKITSTATS=0 \
		--cflag="-include$E/IOHIDFamily/include/pd_hid_compat.h" \
		--cflag="-include$F/compat/hid-compat.h" \
		--cflag="-D__builtin_xnu_types_compatible(a,b)=1" \
		--cflag=-Wno-everything $HID_SRCS IOHIDSystem/IOHIDDescriptorParser/*.c
)

# IOGraphicsFamily (PureDarwin open-source port of IOGraphicsFamily)
(
	cd "$E/IOGraphicsFamily"
	$K "$O/IOGraphicsFamily" --kext-view \
		-I "$E/IOGraphicsFamily" -I "$E/IOGraphicsFamily/IOKit" -I "$E/IOGraphicsFamily/IOKit/graphics/tl" \
		-I "$E" -I "$E/GTrace/Kernel" -I "$E/GMetric" -I "$E/IOPCIFamily/include" \
		-I "$E/IOACPIFamily/include" -I "$E/IONDRVSupport" \
		-I "$E/IOHIDFamily/IOHIDSystem" -I "$E/IOHIDFamily/IOHIDSystem/IOKit/hidsystem" \
		--after "$W/shim-inc" --after "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS" --after "$NETINC" \
		-D GTRACE_REVISION=0 -D ENABLE_TELEMETRY=0 -D ENABLE_IONDRV_TELEMETRY=0 -D DEBG_CATEGORIES_BUILD=0x1ffull \
		--drop-def IOKITSTATS -D IOKITSTATS=0 \
		--cflag="-include$F/compat/iographics-compat.h" \
		--cflag="-D__builtin_xnu_types_compatible(a,b)=1" --cflag=-Wno-everything \
		IOBacklightDisplay.cpp IOBootFramebuffer.cpp IODisplay.cpp IODisplayWrangler.cpp \
		IOFramebuffer.cpp IOFramebufferUserClient.cpp IOGraphicsDevice.cpp \
		IOKit/graphics/tl/osmemory.cpp IODisplayWranglerUserClients.cpp IOI2CInterface.cpp
)

for c in kmod-start osmalloc loadtag kalloc-type dso-handle iographics-pci-stub; do
	( cd "$F/compat" && $K "$O/compat/$c" --kext-view "$c.c" )
done

python3 "$ROOT_DIR/scripts/free-kc/genspec.py" "$S" "$O" "$O/specs" \
	corecrypto amfi pthread IOStorageFamily HFSEncodings hfs IONetworkingFamily IOHIDFamily IOGraphicsFamily

# 5. xnulinux bridge kexts
N="$O/specs/corecrypto.json $O/specs/amfi.json $O/specs/pthread.json $O/specs/IOStorageFamily.json $O/specs/HFSEncodings.json $O/specs/hfs.json $O/specs/IONetworkingFamily.json $O/specs/IOHIDFamily.json $O/specs/IOGraphicsFamily.json"
for k in XnuCPU XnuDisk XnuDrm XnuEthernet XnuInput XnuDisplay XnuTmpfs XnuSandbox XnuGPUWrangler; do
	extra_inc=()
	src=("$k.cpp")
	spec="$ROOT_DIR/kexts/$k/$k.json"
	if [ "$k" = "XnuDisk" ]; then
		extra_inc=(-I "$E/IOStorageFamily/include")
	elif [ "$k" = "XnuEthernet" ]; then
		extra_inc=(-I "$W/netinc" --after "$W/shim-inc" --cflag="-include$F/compat/ionet-compat.h" -D __PRIVATE_SPI__ \
			--drop-def IOKITSTATS -D IOKITSTATS=0 --cflag="-D__builtin_xnu_types_compatible(a,b)=1")
	elif [ "$k" = "XnuInput" ]; then
		extra_inc=(-I "$E/IOHIDFamily" -I "$E/IOHIDFamily/include" -I "$E/IOHIDFamily/IOHIDFamily" -I "$E/IOHIDFamily/IOHIDSystem" \
			-I "$E/IOHIDFamily/IOHIDSystem/IOKit/hidsystem" --after "$W/shim-inc" \
			--drop-def IOKITSTATS -D IOKITSTATS=0 \
			--cflag="-include$F/compat/hid-compat.h" --cflag="-D__builtin_xnu_types_compatible(a,b)=1")
	elif [ "$k" = "XnuTmpfs" ]; then
		src=(XnuTmpfs.cpp tmpfs.c)   # the file system (C) and its IOKit registration
	elif [ "$k" = "XnuSandbox" ]; then
		src=(sandbox.c)   # a MAC policy: no IOKit class, started with the kext
	elif [ "$k" = "XnuDisplay" ]; then
		src=(XnuDisplay_x86_64.cpp)
		spec="$ROOT_DIR/kexts/$k/XnuDisplay-x86_64.json"
		extra_inc=(-I "$E/IOGraphicsFamily" -I "$E/IOGraphicsFamily/IOKit" -I "$E/IOHIDFamily/IOHIDSystem" \
			-I "$E/IOHIDFamily/IOHIDSystem/IOKit/hidsystem" --after "$W/shim-inc" \
			--drop-def IOKITSTATS -D IOKITSTATS=0 \
			--cflag="-include$F/compat/iographics-compat.h" --cflag="-D__builtin_xnu_types_compatible(a,b)=1")
	fi
	( cd "$ROOT_DIR/kexts/$k" && $K "$O/$k" "${extra_inc[@]}" --after "$NETINC" "${src[@]}" )
	python3 - "$spec" "$O/$k/objects.json" "$O/specs/$k.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
d['objects'] = sys.argv[2]
d.pop('patch_personalities', None)   # patches of Apple kexts (IOTimeSyncFamily) this free collection does not have
if 'com.apple.iokit.IOHIDFamily' in d.get('libraries', {}):
	d['libraries']['com.apple.iokit.IOHIDFamily'] = '1.5.2'
json.dump(d, open(sys.argv[3], 'w'), indent=1)
PY
	N="$N $O/specs/$k.json"
done

# 6. Build empty x86_64 MH_FILESET template and link kc-x86_64.bin
KVER="$(strings "$ROOT_DIR/build/kernel-x86_64.macho" | sed -n 's/^Darwin Kernel Version \([0-9.]*\):.*/\1/p' | head -1)"
python3 "$ROOT_DIR/scripts/free-kc/mk-template.py" \
	"$ROOT_DIR/scripts/free-kc/layout-x86_64.json" "$XNU_SRC_DIR" "$KVER" "$W/kc-template.bin"

python3 "$ROOT_DIR/scripts/kclink/kclink.py" \
	"$W/kc-template.bin" "$ROOT_DIR/build/kernel-x86_64.macho" "$OUT" --native $N
echo "KC_BUILD_OK: $OUT"
