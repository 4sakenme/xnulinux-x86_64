#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Automated QEMU/KVM smoke test for fki.ko and xnu.ko on x86_64 (Milestone M1.1).
# NEVER loads modules on the host; runs everything inside an ephemeral KVM guest.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"

# The guest boots GUEST_KERNEL and the modules are built against GUEST_KDIR (scripts/x86_64/guest-kernel.sh makes a
# pair that is not the host's); without them, the host's own kernel and headers.
KVER=$(uname -r)
if [ -n "${GUEST_KDIR:-}" ]; then
	KDIR="$GUEST_KDIR"
elif [ -d "/lib/modules/$KVER/build" ]; then
	KDIR="/lib/modules/$KVER/build"
elif [ -d "$ROOT/build/kheaders/usr/lib/modules/$KVER/build" ]; then
	KDIR="$ROOT/build/kheaders/usr/lib/modules/$KVER/build"
else
	echo "Fetching matching Arch linux-headers for $KVER into build/kheaders..."
	mkdir -p "$ROOT/build/kheaders"
	PKG_URL=$(pacman -Sp linux-headers 2>/dev/null || echo "https://geo.mirror.pkgbuild.com/core/os/x86_64/linux-headers-$(echo "$KVER" | sed 's/-arch/.arch/')-x86_64.pkg.tar.zst")
	curl -fsSL "$PKG_URL" -o "$ROOT/build/kheaders.pkg.tar.zst"
	tar --zstd -xf "$ROOT/build/kheaders.pkg.tar.zst" -C "$ROOT/build/kheaders"
	rm -f "$ROOT/build/kheaders.pkg.tar.zst"
	KDIR="$ROOT/build/kheaders/usr/lib/modules/$KVER/build"
fi

echo "=== Building fki.ko (KDIR=$KDIR) ==="
make -s -C "$KDIR" M="$ROOT/fki-ko" modules

echo "=== Building xnu.ko (KDIR=$KDIR) ==="
make -s -C "$KDIR" M="$ROOT/xnu-ko" KBUILD_EXTRA_SYMBOLS="$ROOT/fki-ko/Module.symvers" modules

echo "=== Checking xnu.ko symbol imports & module licenses ==="
make -s -C "$ROOT/xnu-ko" check-imports
test "$(modinfo -F license "$ROOT/fki-ko/fki.ko")" = "GPL"
test "$(modinfo -F license "$ROOT/xnu-ko/xnu.ko")" = "Proprietary"

echo "=== Building x86_64 Mach-O M1.1 & M1.2 smoke images ==="
mkdir -p "$ROOT/build/x86_64"
clang --target=x86_64-apple-darwin -ffreestanding -fno-builtin -fno-stack-protector \
	-fno-common -fPIC -fcf-protection=branch -O2 -Wall -Wextra \
	-c "$ROOT/tests/x86_64/smoke_xnu.c" -o "$ROOT/build/x86_64/smoke_xnu.o"
ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -static -e _xnu_smoke_entry \
	-o "$ROOT/build/x86_64/kernel-x86_64.macho" "$ROOT/build/x86_64/smoke_xnu.o"

if [ -n "${KERNEL_IMAGE:-}" ]; then
	cp "$KERNEL_IMAGE" "$ROOT/build/x86_64/kernel-m12.macho"
else
	clang --target=x86_64-apple-darwin -ffreestanding -fno-builtin -fno-stack-protector \
		-fno-common -fPIC -O2 -Wall -Wextra \
		-c "$ROOT/tests/x86_64/m12_boot_test.c" -o "$ROOT/build/x86_64/m12_boot_test.o"
	ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -static \
		-e _i386_init -o "$ROOT/build/x86_64/kernel-m12.macho" "$ROOT/build/x86_64/m12_boot_test.o"
	python3 - "$ROOT/build/x86_64/kernel-m12.macho" <<'PY'
import struct, sys
from pathlib import Path
p = Path(sys.argv[1])
b = bytearray(p.read_bytes())
magic, _, _, _, ncmds, _, _, _ = struct.unpack_from('<8I', b, 0)
assert magic == 0xfeedfacf
off = 32
vmlow = None
symtab = None
for _ in range(ncmds):
    cmd, csz = struct.unpack_from('<II', b, off)
    if cmd == 0x19:
        name = b[off+8:off+24].split(b'\0', 1)[0]
        vmaddr, vmsize = struct.unpack_from('<QQ', b, off+24)
        if vmsize and name != b'__PAGEZERO':
            vmlow = vmaddr if vmlow is None else min(vmlow, vmaddr)
    elif cmd == 0x2:
        symtab = struct.unpack_from('<IIII', b, off+8)
    off += csz
delta = 0xffffff8000200000 - vmlow
off = 32
for _ in range(ncmds):
    cmd, csz = struct.unpack_from('<II', b, off)
    if cmd == 0x19:
        name = b[off+8:off+24].split(b'\0', 1)[0]
        vmaddr, vmsize = struct.unpack_from('<QQ', b, off+24)
        nsects = struct.unpack_from('<I', b, off+64)[0]
        if vmsize and name != b'__PAGEZERO':
            struct.pack_into('<Q', b, off+24, (vmaddr + delta) & 0xffffffffffffffff)
            for s in range(nsects):
                so = off + 72 + s * 80
                sa = struct.unpack_from('<Q', b, so+32)[0]
                struct.pack_into('<Q', b, so+32, (sa + delta) & 0xffffffffffffffff)
    off += csz
if symtab:
    symoff, nsyms, _, _ = symtab
    for i in range(nsyms):
        no = symoff + i * 16
        n_type = b[no+4]
        if (n_type & 0x0e) == 0x0e:
            nv = struct.unpack_from('<Q', b, no+8)[0]
            struct.pack_into('<Q', b, no+8, (nv + delta) & 0xffffffffffffffff)
p.write_bytes(b)
PY
fi

echo "=== Building minimal initramfs ==="
INITRAMFS="$ROOT/build/x86_64/initramfs"
INITRD="$ROOT/build/x86_64/initramfs.cpio.gz"
rm -rf "$INITRAMFS"
mkdir -p "$INITRAMFS"/{proc,sys,dev,lib/firmware/xnu}

gcc -O2 -Wall -Wextra -static "$ROOT/tests/x86_64/kvm_init.c" -o "$INITRAMFS/init"
cp "$ROOT/fki-ko/fki.ko" "$INITRAMFS/fki.ko"
cp "$ROOT/xnu-ko/xnu.ko" "$INITRAMFS/xnu.ko"
cp "$ROOT/build/x86_64/kernel-x86_64.macho" "$INITRAMFS/lib/firmware/xnu/kernel-x86_64.macho"
cp "$ROOT/build/x86_64/kernel-m12.macho" "$INITRAMFS/lib/firmware/xnu/kernel-m12.macho"
if [ -n "${XNU_BOOTARGS:-}" ]; then
	printf '%s' "$XNU_BOOTARGS" > "$INITRAMFS/xnu_bootargs"
fi
if [ -n "${XNU_IDLE_MAX:-}" ]; then
	printf '%s' "$XNU_IDLE_MAX" > "$INITRAMFS/xnu_idle_max"
fi
DRIVE_ARGS=()
if [ -n "${DISK_IMAGE:-}" ] && [ -f "$DISK_IMAGE" ]; then
	DRIVE_ARGS=(-drive "file=$DISK_IMAGE,format=raw,if=virtio")
fi

( cd "$INITRAMFS" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -1 > "$INITRD" )

echo "=== Running QEMU/KVM ==="
LOG=/tmp/xnulinux-kvm.log
rm -f "$LOG"
timeout "${KVM_TIMEOUT:-35s}" qemu-system-x86_64 \
	-enable-kvm -cpu host,+invtsc \
	-m 6G -smp 2 -display none -no-reboot \
	-serial "file:$LOG" \
	-kernel "${GUEST_KERNEL:-/boot/vmlinuz-linux}" \
	-initrd "$INITRD" \
	"${DRIVE_ARGS[@]}" \
	-append "console=ttyS0 nokaslr pti=off ibt=off panic=-1 mem=4G ${KVM_LOGLEVEL:+loglevel=$KVM_LOGLEVEL}" || true

echo "=== Serial log ($LOG) ==="
cat "$LOG"
