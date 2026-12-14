#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build PureDarwin XNU (x86_64) with xnu-patches/x86_64/ on Arch Linux without Nix.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PD_DIR="$ROOT_DIR/build/puredarwin-xnu"
XNU_SRC="$PD_DIR/src/Kernel/xnu"
TC_BIN="$ROOT_DIR/build/toolchain/bin"
WRAP_DIR="$ROOT_DIR/build/toolchain/wrappers"
XNU_OBJ="$ROOT_DIR/build/xnu-x86_64-obj"
XNU_SYM="$ROOT_DIR/build/xnu-x86_64-sym"
XNU_DST="$ROOT_DIR/build/xnu-x86_64-dst"
FIREHOSE_DIR="$ROOT_DIR/build/xnu-x86_64-firehose"
OUT_KERNEL="$ROOT_DIR/build/kernel-x86_64.macho"

TRIPLE="x86_64-apple-darwin20.4"

for tool in unifdef migcom "${TRIPLE}-ld" "${TRIPLE}-strip" "${TRIPLE}-lipo" "${TRIPLE}-nm" "${TRIPLE}-ar" "${TRIPLE}-libtool"; do
    if [ ! -x "$TC_BIN/$tool" ]; then
        echo "ERROR: Missing toolchain binary: $TC_BIN/$tool" >&2
        exit 1
    fi
done

mkdir -p "$WRAP_DIR" "$XNU_OBJ" "$XNU_SYM" "$XNU_DST" "$FIREHOSE_DIR"

# 1. Create minimal host/target wrappers
# XNU's generators (bsd/kern/makesyscalls.sh, ...) are written for gawk: mawk, Debian's and Ubuntu's awk, prints their
# \( escapes as is and init_sysent.c does not compile. awk is gawk for the build wherever the host's awk is.
GAWK="$(command -v gawk || true)"
if [ -z "$GAWK" ]; then
    echo "ERROR: gawk not found (XNU's generators need it, not mawk)" >&2
    exit 1
fi
ln -sf "$GAWK" "$WRAP_DIR/awk"
cat > "$WRAP_DIR/sw_vers" <<'EOF'
#!/bin/sh
echo 11.3
EOF
chmod +x "$WRAP_DIR/sw_vers"

cat > "$WRAP_DIR/clang" <<EOF
#!/bin/sh
exec /usr/bin/clang -target $TRIPLE -w "\$@"
EOF
chmod +x "$WRAP_DIR/clang"

cat > "$WRAP_DIR/clang++" <<EOF
#!/bin/sh
exec /usr/bin/clang++ -target $TRIPLE -w "\$@"
EOF
chmod +x "$WRAP_DIR/clang++"

ln -sf "$WRAP_DIR/clang" "$WRAP_DIR/cc"
ln -sf "$WRAP_DIR/clang++" "$WRAP_DIR/c++"

cat > "$WRAP_DIR/xcrun" <<EOF
#!/bin/sh
find_mode=0
while [ \$# -gt 0 ]; do
  case "\$1" in
    -sdk) shift 2 ;;
    -find|--find) find_mode=1; shift ;;
    -verbose) shift ;;
    -*) shift ;;
    *) break ;;
  esac
done
tool="\${1:-}"
if [ -z "\$tool" ]; then
  exit 1
fi
case "\$tool" in
  clang|cc) resolved="$WRAP_DIR/clang" ;;
  clang++|c++) resolved="$WRAP_DIR/clang++" ;;
  ld) resolved="$TC_BIN/${TRIPLE}-ld" ;;
  strip) resolved="$TC_BIN/${TRIPLE}-strip" ;;
  lipo) resolved="$TC_BIN/${TRIPLE}-lipo" ;;
  nm) resolved="$TC_BIN/${TRIPLE}-nm" ;;
  ar) resolved="$TC_BIN/${TRIPLE}-ar" ;;
  ranlib) resolved="$TC_BIN/${TRIPLE}-ranlib" ;;
  libtool) resolved="$TC_BIN/${TRIPLE}-libtool" ;;
  codesign_allocate) resolved="$TC_BIN/${TRIPLE}-codesign_allocate" ;;
  nmedit) resolved="$TC_BIN/${TRIPLE}-nmedit" ;;
  ctf_insert) resolved="$TC_BIN/${TRIPLE}-ctf_insert" ;;
  migcom) resolved="$TC_BIN/migcom" ;;
  unifdef) resolved="$TC_BIN/unifdef" ;;
  dsymutil) resolved="$WRAP_DIR/dsymutil" ;;
  *) resolved="\$(command -v "\$tool" 2>/dev/null || true)" ;;
esac
if [ "\$find_mode" = "1" ]; then
  if [ -n "\$resolved" ]; then
    echo "\$resolved"
    exit 0
  fi
  exit 1
fi
if [ -n "\$resolved" ]; then
  shift
  exec "\$resolved" "\$@"
fi
echo "xcrun wrapper: unknown tool '\$tool'" >&2
exit 1
EOF
chmod +x "$WRAP_DIR/xcrun"

cat > "$WRAP_DIR/dsymutil" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$WRAP_DIR/dsymutil"

for noop in ctfconvert ctfmerge; do
  cat > "$WRAP_DIR/$noop" <<'EOF'
#!/bin/sh
exit 0
EOF
  chmod +x "$WRAP_DIR/$noop"
done

cat > "$WRAP_DIR/mig" <<EOF
#!/bin/sh
export MIGCOM="$TC_BIN/migcom"
exec bash "$PD_DIR/tools/mig/mig.sh" "\$@"	# #!/bin/sh with bash arrays: dash (Debian's sh) cannot run it
EOF
chmod +x "$WRAP_DIR/mig"

cat > "$WRAP_DIR/iig" <<'EOF'
#!/bin/sh
hdr=""
impl=""
while [ $# -gt 0 ]; do
  case "$1" in
    --header) hdr="$2"; shift 2 ;;
    --impl) impl="$2"; shift 2 ;;
    --) break ;;
    *) shift ;;
  esac
done
[ -n "$hdr" ] && : > "$hdr"
[ -n "$impl" ] && : > "$impl"
exit 0
EOF
chmod +x "$WRAP_DIR/iig"

# 2. Reset & apply xnu-patches/x86_64/ idempotently (unless INCREMENTAL=1)
if [ "${INCREMENTAL:-0}" != "1" ]; then
git -C "$PD_DIR" checkout -- src/Kernel/xnu
rm -f "$XNU_SRC/osfmk/i386/linux64_x86.c" "$XNU_SRC/bsd/kern/linux64_host.c"
rm -rf "$XNU_SRC/EXTERNAL_HEADERS/linux64"
mkdir -p "$XNU_SRC/EXTERNAL_HEADERS/linux64"
cp "$ROOT_DIR"/xnu-patches/include/linux64*.h "$XNU_SRC/EXTERNAL_HEADERS/linux64/"

for p in "$ROOT_DIR"/xnu-patches/x86_64/*.patch; do
    echo "Applying $(basename "$p")..."
    git -C "$PD_DIR" apply --directory=src/Kernel/xnu "$p"
done

# Patch build-time paths in MakeInc.cmd.in & Makefile & make_symbol_aliasing.sh.in (local build only)
sed -i 's#/bin/pwd#pwd#g' "$XNU_SRC/Makefile"
sed -i "s#/usr/local/osxcross/bin/xcrun#$WRAP_DIR/xcrun#g; s#/usr/bin/xcrun#$WRAP_DIR/xcrun#g" "$XNU_SRC/cmake/MakeInc.cmd.in"
sed -i -E 's#(^|[[:space:]=])/(usr/)?bin/([A-Za-z_]+)#\1\3#g' "$XNU_SRC/cmake/MakeInc.cmd.in"
sed -i '1s|.*|#!/usr/bin/env bash|' "$XNU_SRC/cmake/make_symbol_aliasing.sh.in"
sed -i "1c#!$TC_BIN/tcsh -f" "$XNU_SRC/SETUP/config/doconf"
sed -i "s#/usr/local/osxcross/bin/xcrun#$WRAP_DIR/xcrun#g; s#/usr/bin/xcrun#$WRAP_DIR/xcrun#g" "$PD_DIR/tools/mig/mig.sh"
fi

# 3. Preprocess CMake templates into XNU_OBJ
export LC_ALL=C
export PATH="$WRAP_DIR:$TC_BIN:$PATH"
export DEVELOPER_DIR="/tmp/pd-empty-dev"
export DARWIN_SDK_ROOT="/tmp/pd-empty-sdk"
export SDKROOT="$DARWIN_SDK_ROOT"
export SDKROOT_RESOLVED="$DARWIN_SDK_ROOT"
export HOST_SDKROOT_RESOLVED="$DARWIN_SDK_ROOT"
export PLATFORM="MacOSX"
export MACOSX_DEPLOYMENT_TARGET="11.3"
export SDKVERSION="11.3"
export ZERO_AR_DATE=1
export HOST_GM4="$(command -v m4)"

# Create dummy empty SDK dir if needed by scripts
mkdir -p "$DARWIN_SDK_ROOT/usr/include"

AVAIL_PL="$PD_DIR/src/Libraries/AvailabilityVersions/availability.pl"
FIREHOSE_INC="$PD_DIR/src/Libraries/libSystem/libdispatch/src/firehose/include"
PTHREAD_INC="$PD_DIR/src/Libraries/libSystem/pthread/include"

cmake \
    -D XNU_SRC="$XNU_SRC" \
    -D DARWIN_KERNEL_VERSION=25.5.0 \
    -D XNU_OBJ="$XNU_OBJ" \
    -D CODESIGN_ALLOCATE_PATH="$TC_BIN/${TRIPLE}-codesign_allocate" \
    -D CTFCONVERT_PATH="$WRAP_DIR/ctfconvert" \
    -D CTFMERGE_PATH="$WRAP_DIR/ctfmerge" \
    -D CTFINSERT_PATH="$TC_BIN/${TRIPLE}-ctf_insert" \
    -D AVAILABILITY_PL_PATH="$AVAIL_PL" \
    -D LD_PATH="$TC_BIN/${TRIPLE}-ld" \
    -D MIG_PATH="$WRAP_DIR/mig" \
    -D MIGCOM_PATH="$TC_BIN/migcom" \
    -D STRIP_PATH="$TC_BIN/${TRIPLE}-strip" \
    -D LIPO_PATH="$TC_BIN/${TRIPLE}-lipo" \
    -D NM_PATH="$TC_BIN/${TRIPLE}-nm" \
    -D NMEDIT_PATH="$TC_BIN/${TRIPLE}-nmedit" \
    -D LIBTOOL_PATH="$TC_BIN/${TRIPLE}-libtool" \
    -D UNIFDEF_PATH="$TC_BIN/unifdef" \
    -D DSYMUTIL_PATH="$WRAP_DIR/dsymutil" \
    -D FIREHOSE_KERNEL_LIBRARY_PATH="$FIREHOSE_DIR/libfirehose_kernel.a" \
    -D FIREHOSE_KERNEL_HEADER_PATH="$FIREHOSE_INC" \
    -D PTHREAD_HEADER_PATH="$PTHREAD_INC" \
    -P "$XNU_SRC/preprocess_files.cmake"

if [ ! -f "$FIREHOSE_DIR/libfirehose_kernel.a" ]; then
# 4. Export XNU headers first (needed to compile libfirehose_kernel.a)
# Both makes run with SHELL=bash: XNU's makefiles compute the kernel's __HIB and __TEXT bases with bash's $[ ]
# arithmetic in $(shell ...), which dash (Debian's and Ubuntu's sh) prints as garbage, and ld then fails with
# "Section (__TEXT/__mach_header) overlaps fixed address section (__HIB/__common)".
echo "Exporting XNU headers..."
env -u CC -u CXX -u NM -u CTFCONVERT -u CTFMERGE -u CTFINSERT \
    LD="$TC_BIN/${TRIPLE}-ld" STRIP="$TC_BIN/${TRIPLE}-strip" \
    HOST_CC=/usr/bin/clang \
    PUREDARWIN_XNU_TAG="xnu-12377.121.6~1" \
    make -j"$(nproc)" -C "$XNU_SRC" exporthdrs SHELL="$BASH" \
    ARCH_CONFIGS=X86_64 KERNEL_CONFIGS=RELEASE BUILD_LTO=0 \
    RC_DARWIN_KERNEL_VERSION=25.5.0 BUILD_WERROR=0 BUILD_DSYM=0 \
    PUREDARWIN_SKIP_SYMBOLSETS=1 DO_CTFMERGE=0 \
    SRCROOT="$XNU_SRC" OBJROOT="$XNU_OBJ" SYMROOT="$XNU_SYM" DSTROOT="$XNU_DST"

# 5. Build libfirehose_kernel.a
echo "Building libfirehose_kernel.a..."
"$WRAP_DIR/clang" -c -O2 -mkernel -arch x86_64 \
    -DKERNEL=1 -DDISPATCH_USE_DTRACE=0 \
    -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 \
    -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 \
    -Wno-packed -Wno-error=implicit-function-declaration -Wno-implicit-function-declaration \
    -I"$FIREHOSE_INC" \
    -I"$PD_DIR/src/Libraries/libSystem/libdispatch/src/firehose/src" \
    -I"$PD_DIR/src/Libraries/libSystem/libdispatch" \
    -I"$PD_DIR/src/Libraries/AvailabilityVersions/include" \
    -I"$PD_DIR/src/Libraries/libSystem/libplatform/include" \
    -I"$PD_DIR/src/Libraries/libSystem/libplatform/private" \
    -I"$PD_DIR/src/Libraries/libSystem/libplatform/internal" \
    -I"$PTHREAD_INC" \
    -I"$XNU_DST/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders" \
    -I"$XNU_DST/System/Library/Frameworks/Kernel.framework/Versions/A/Headers" \
    -I"$XNU_DST/System/Library/Frameworks/System.framework/Versions/B/PrivateHeaders" \
    -I"$XNU_DST/System/Library/Frameworks/System.framework/Versions/B/Headers" \
    -I"$XNU_SRC/libkern" \
    -I"$XNU_SRC/bsd" \
    -I"$XNU_SRC/osfmk" \
    -I"$XNU_SRC/osfmk/libsa" \
    -I"$XNU_SRC/iokit" \
    -I"$XNU_SRC/EXTERNAL_HEADERS" \
    "$PD_DIR/src/Libraries/libSystem/libdispatch/src/firehose/src/firehose_buffer.c" \
    -o "$FIREHOSE_DIR/firehose_buffer.o"
"$TC_BIN/${TRIPLE}-ar" rcs "$FIREHOSE_DIR/libfirehose_kernel.a" "$FIREHOSE_DIR/firehose_buffer.o"
fi

# 6. Build and install XNU RELEASE_X86_64
echo "Building XNU RELEASE_X86_64..."
env -u CC -u CXX -u NM -u CTFCONVERT -u CTFMERGE -u CTFINSERT \
    LD="$TC_BIN/${TRIPLE}-ld" STRIP="$TC_BIN/${TRIPLE}-strip" \
    HOST_CC=/usr/bin/clang \
    PUREDARWIN_XNU_TAG="xnu-12377.121.6~1" \
    make -j"$(nproc)" -C "$XNU_SRC" install SHELL="$BASH" \
    ARCH_CONFIGS=X86_64 KERNEL_CONFIGS=RELEASE BUILD_LTO=0 \
    RC_DARWIN_KERNEL_VERSION=25.5.0 BUILD_WERROR=0 BUILD_DSYM=0 \
    PUREDARWIN_SKIP_SYMBOLSETS=1 DO_CTFMERGE=0 \
    SRCROOT="$XNU_SRC" OBJROOT="$XNU_OBJ" SYMROOT="$XNU_SYM" DSTROOT="$XNU_DST"

BUILT_KERNEL="$XNU_DST/System/Library/Kernels/kernel"
if [ ! -f "$BUILT_KERNEL" ]; then
    echo "ERROR: Built kernel not found at $BUILT_KERNEL" >&2
    find "$XNU_DST" -maxdepth 4 -name "kernel*" >&2 || true
    exit 1
fi

cp -f "$BUILT_KERNEL" "$OUT_KERNEL"
echo "XNU_BUILD_OK: $OUT_KERNEL"
file "$OUT_KERNEL"
"$TC_BIN/${TRIPLE}-nm" "$OUT_KERNEL" | grep -E ' _(vstart|i386_init|linux64_hook)$' || true
