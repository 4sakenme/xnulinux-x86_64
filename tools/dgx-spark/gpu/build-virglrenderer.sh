#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build and install virglrenderer with Venus (/usr/local) for xnudrmd's virglrenderer backend, with our patches
# (gpu/venus/virglrenderer-patches). Ubuntu 24.04's 1.0.0 fails vkCreateDevice on NVIDIA's driver.
# A commit of the main branch: no release up to 1.3.0 passes VK_KHR_maintenance8 on, which Metal's sample at a texel
# offset known only at run time needs (without it a switch of 256 samples, 40 s in NVIDIA's compiler).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
V=7b0f9d6ad3a8aca067f086fd9999a37a167d3a6e
PROTO=1.1.3	# the Venus protocol that commit builds with (its subprojects/venus-protocol.wrap)
G=https://gitlab.freedesktop.org/virgl
W=${W:-$HOME/w/virglrenderer}; mkdir -p "$W"; cd "$W"
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq build-essential meson ninja-build pkg-config libdrm-dev \
  libepoxy-dev libvulkan-dev libgbm-dev libegl-dev python3-yaml python3-mako >/dev/null
# (under another name until it is whole: an error page or a transfer cut short is not the tarball of the next run)
get() { [ -f "$1" ] || { curl -fsSLo "$1.part" "$2"; mv "$1.part" "$1"; }; }
get virglrenderer-$V.tar.gz $G/virglrenderer/-/archive/$V/virglrenderer-$V.tar.gz
get venus-protocol-$PROTO.tar.gz $G/venus-protocol/-/archive/v$PROTO/venus-protocol-v$PROTO.tar.gz
rm -rf src && mkdir -p src/subprojects/venus-protocol-$PROTO && tar -C src --strip-components=1 -xf virglrenderer-$V.tar.gz
tar -C src/subprojects/venus-protocol-$PROTO --strip-components=1 -xf venus-protocol-$PROTO.tar.gz
for p in "$HERE"/../../../gpu/venus/virglrenderer-patches/*.patch; do patch -d src -p1 --no-backup-if-mismatch -s < "$p"; done
# A process for each context (the default), not a thread: NVIDIA's driver gives one process about 512 open device files,
# a context with a device holds 10 to 75 of them, and past that vkCreateDevice fails (VK_ERROR_INITIALIZATION_FAILED):
# with every context in one process the twentieth-odd client of a macOS desktop got the software renderer instead.
# One context's crash also no longer takes the others' with it.
meson setup src/build src --prefix=/usr/local --buildtype=release --wrap-mode=nodownload -Dvenus=true \
  -Drender-server-worker=process >/dev/null
ninja -C src/build > ninja.log 2>&1 || { grep -E "error|FAILED" ninja.log | head -30; exit 1; }
sudo ninja -C src/build install >/dev/null
sudo ldconfig
pkg-config --modversion virglrenderer
