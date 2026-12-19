#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build a minimal GPT + HFS+ disk image (build/puredarwin-x86_64.img) for x86_64 XNU/PureDarwin
# without running insmod/mount on the host: uses a 2s QEMU/KVM helper with hfsplus.ko.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${1:-$ROOT/build/puredarwin-x86_64.img}"
LAUNCHD="${2:-$ROOT/build/x86_64/pd_launchd_smoke.macho}"
WORK="$ROOT/build/x86_64/mkdisk-work"
# The helper VM boots GUEST_KERNEL with modules from GUEST_MODULES (scripts/x86_64/guest-kernel.sh); without them, the
# host's own kernel and modules.
GUEST_KERNEL="${GUEST_KERNEL:-/boot/vmlinuz-linux}"
GUEST_MODULES="${GUEST_MODULES:-/lib/modules/$(uname -r)}"
MOD_DIR="$GUEST_MODULES/kernel/fs"

if [ "$LAUNCHD" = "$ROOT/build/x86_64/pd_launchd_smoke.macho" ] && \
   [ ! -f "$LAUNCHD" -o "$ROOT/tests/x86_64/pd_launchd_smoke.c" -nt "$LAUNCHD" ]; then
	mkdir -p "$ROOT/build/x86_64"
	clang -target x86_64-apple-darwin -O2 -ffreestanding -nostdlib -fno-stack-protector -mno-red-zone \
		-mno-sse -mno-avx -c "$ROOT/tests/x86_64/pd_launchd_smoke.c" -o "$ROOT/build/x86_64/pd_launchd_smoke.o"
	"$ROOT/build/toolchain/bin/x86_64-apple-darwin20.4-ld" -arch x86_64 -static -e _start \
		-o "$LAUNCHD" "$ROOT/build/x86_64/pd_launchd_smoke.o"
fi
[ -f "$LAUNCHD" ] || { echo "Missing $LAUNCHD" >&2; exit 1; }
rm -rf "$WORK"
mkdir -p "$WORK/initramfs"/{proc,sys,dev,mnt}

# 1. Build 62 MiB HFS+ partition
truncate -s 62M "$WORK/hfs.part"
mkfs.hfsplus -v PureDarwin "$WORK/hfs.part" >/dev/null

# 2. Unpack nls_utf8.ko and hfsplus.ko for the QEMU helper (never loaded on host!)
zstd -dq -c "$MOD_DIR/nls/nls_utf8.ko.zst" > "$WORK/initramfs/nls_utf8.ko"
if [ -f "$GUEST_MODULES/kernel/drivers/cdrom/cdrom.ko.zst" ]; then	# a module on Arch, built in on Ubuntu
	zstd -dq -c "$GUEST_MODULES/kernel/drivers/cdrom/cdrom.ko.zst" > "$WORK/initramfs/cdrom.ko"
fi
zstd -dq -c "$MOD_DIR/hfsplus/hfsplus.ko.zst" > "$WORK/initramfs/hfsplus.ko"
cp "$LAUNCHD" "$WORK/initramfs/launchd"

cat > "$WORK/mkdisk_init.c" <<'EOF'
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int load_mod(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	long r = syscall(SYS_finit_module, fd, "", 0);
	close(fd);
	return (int)r;
}

static int copy_file(const char *src, const char *dst, mode_t mode)
{
	int in = open(src, O_RDONLY);
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
	char buf[8192];
	ssize_t n;
	if (in < 0 || out < 0)
		return -1;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		write(out, buf, (size_t)n);
	close(in);
	close(out);
	chmod(dst, mode);
	return 0;
}

int main(void)
{
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	load_mod("/nls_utf8.ko");
	load_mod("/cdrom.ko");
	if (load_mod("/hfsplus.ko") < 0) {
		perror("hfsplus");
		goto out;
	}
	if (mount("/dev/vda", "/mnt", "hfsplus", 0, NULL) < 0) {
		perror("mount /dev/vda");
		goto out;
	}
	mkdir("/mnt/sbin", 0755);
	mkdir("/mnt/bin", 0755);
	mkdir("/mnt/dev", 0755);
	mkdir("/mnt/etc", 0755);
	mkdir("/mnt/tmp", 01777);
	mkdir("/mnt/var", 0755);
	mkdir("/mnt/usr", 0755);
	mkdir("/mnt/System", 0755);
	mkdir("/mnt/System/Library", 0755);
	mkdir("/mnt/System/Library/Extensions", 0755);
	if (copy_file("/launchd", "/mnt/sbin/launchd", 0755) == 0)
		printf("MKDISK_OK: /sbin/launchd installed\n");
	else
		perror("copy launchd");
	sync();
	umount("/mnt");
out:
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
EOF

gcc -O2 -static "$WORK/mkdisk_init.c" -o "$WORK/initramfs/init"
( cd "$WORK/initramfs" && find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -1 > "$WORK/initrd.cpio.gz" )

timeout 15s qemu-system-x86_64 \
	-enable-kvm -cpu host -m 512M -display none -no-reboot \
	-serial "file:$WORK/mkdisk.log" \
	-kernel "$GUEST_KERNEL" \
	-initrd "$WORK/initrd.cpio.gz" \
	-drive "file=$WORK/hfs.part,format=raw,if=virtio" \
	-append "console=ttyS0 quiet panic=-1" || true

grep -q "MKDISK_OK" "$WORK/mkdisk.log" || { cat "$WORK/mkdisk.log"; exit 1; }
fsck.hfsplus -n "$WORK/hfs.part"

# 3. Wrap into 64 MiB GPT image with Apple_HFS partition at LBA 2048
truncate -s 64M "$OUT"
parted -s "$OUT" mklabel gpt mkpart PureDarwin hfs+ 2048s 129023s
python3 - "$OUT" <<'PY'
import struct, sys, uuid, zlib
p = sys.argv[1]
f = open(p, 'r+b')
f.seek(512)
hdr = bytearray(f.read(92))
lba, n, esz = struct.unpack('<QIi', hdr[72:88])
f.seek(lba * 512)
ents = bytearray(f.read(n * esz))
# Apple_HFS GUID: 48465300-0000-11AA-AA11-00306543ECAC (mixed-endian GPT format)
ents[0:16] = uuid.UUID('48465300-0000-11AA-AA11-00306543ECAC').bytes_le
f.seek(lba * 512)
f.write(ents)
hdr[88:92] = struct.pack('<I', zlib.crc32(ents) & 0xffffffff)
hdr[16:20] = b'\0\0\0\0'
hdr[16:20] = struct.pack('<I', zlib.crc32(hdr) & 0xffffffff)
f.seek(512)
f.write(hdr)
# Also update backup GPT header/table at end of disk
blba = struct.unpack('<Q', hdr[32:40])[0]
b_ents_lba = blba - (n * esz + 511) // 512
f.seek(b_ents_lba * 512)
f.write(ents)
bhdr = bytearray(hdr)
struct.pack_into('<QQ', bhdr, 24, blba, 1)
struct.pack_into('<Q', bhdr, 72, b_ents_lba)
bhdr[16:20] = b'\0\0\0\0'
bhdr[16:20] = struct.pack('<I', zlib.crc32(bhdr) & 0xffffffff)
f.seek(blba * 512)
f.write(bhdr)
f.close()
PY

dd if="$WORK/hfs.part" of="$OUT" bs=512 seek=2048 conv=notrunc status=none
echo "DISK_BUILD_OK: $OUT ($(du -h "$OUT" | cut -f1))"
