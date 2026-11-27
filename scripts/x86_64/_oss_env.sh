# SPDX-License-Identifier: GPL-2.0-only
# Shared environment for compiling open-source IOKit families against the x86_64 XNU tree.
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
W="$ROOT_DIR/build/free-kc-x86_64"
export PATH="$ROOT_DIR/build/toolchain/wrappers:$ROOT_DIR/build/toolchain/bin:$PATH"
export XNU_SRC_DIR="$ROOT_DIR/build/puredarwin-xnu/src/Kernel/xnu"
export XNU_OBJ_DIR="$ROOT_DIR/build/xnu-x86_64-obj/RELEASE_X86_64"
export KERNEL_FRAMEWORK="$ROOT_DIR/build/xnu-x86_64-dst/System/Library/Frameworks/Kernel.framework/Versions/A"
export C_RECIPE="bsd/RELEASE/bsd_init.o.json" CPP_RECIPE="iokit/RELEASE/IOPlatformExpert.cpo.json"
NETINC="$ROOT_DIR/build/puredarwin-xnu/src/Libraries/AvailabilityVersions/include"
KCC=(python3 "$ROOT_DIR/scripts/free-kc/kcc.py" --macos "--cflag=-D__builtin_xnu_type_summary(x)=0" "--cflag=-D__builtin_xnu_type_signature(x)=\"\"" "--cflag=-D__builtin_xnu_types_compatible(a,b)=1")
