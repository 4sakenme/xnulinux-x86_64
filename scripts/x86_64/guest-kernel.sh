#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# A guest kernel for the QEMU/KVM tests that is not the host's: Ubuntu 24.04's linux-image, modules and headers for
# GUEST_KVER, downloaded from Launchpad (which keeps every published package), checked against their sha256 and
# unpacked under build/guest-kernel/<version>, never installed. Prints the three variables run-kvm-test.sh and
# mk-puredarwin-disk-x86_64.sh take, for eval:
#   GUEST_KERNEL   the bzImage QEMU boots
#   GUEST_KDIR     the headers fki.ko and xnu.ko are built against
#   GUEST_MODULES  /lib/modules/<version> of that kernel (hfsplus.ko for the disk helper)
# Needs ar (binutils), tar with zstd, sha256sum and curl.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GUEST_KVER="${GUEST_KVER:-6.17.0-42-generic}"
URL="https://launchpad.net/ubuntu/+archive/primary/+files"

case "$GUEST_KVER" in
6.17.0-42-generic)
	PKGS="
linux-image-unsigned-6.17.0-42-generic_6.17.0-42.42_amd64.deb 45b7e98dbad83c111a46129512071edb2793ced0f06db10f8fa3f318b57ea18a
linux-modules-6.17.0-42-generic_6.17.0-42.42_amd64.deb 7a04e0295f578c191f6559ef2e36b47470e5127190abdad2164f84cbca5e677d
linux-modules-extra-6.17.0-42-generic_6.17.0-42.42_amd64.deb 00af4cb0f0240518c401f84dbee6f0a3135c19f56ebf7aad5833a1e5a5e3a031
linux-headers-6.17.0-42-generic_6.17.0-42.42_amd64.deb 4a8ed3a08298ca71f8c121e4bda934b493a6f9e42dab54c758e10e234af12ed8
linux-hwe-6.17-headers-6.17.0-42_6.17.0-42.42_all.deb 0b459c30b3c272eda73f22eefd8e5db22b9d27f9030e7b6f8f6e66714593e03a"
	;;
6.8.0-155-generic)
	PKGS="
linux-image-unsigned-6.8.0-155-generic_6.8.0-155.155_amd64.deb 37142e8a90eeaca30d0b1c8ffe53ea6996be0d676772e9b618da7a4adb18262f
linux-modules-6.8.0-155-generic_6.8.0-155.155_amd64.deb 724188657b98fa17f6d7119d19bacdc51128865e01434a7578255f8a92d0fee8
linux-modules-extra-6.8.0-155-generic_6.8.0-155.155_amd64.deb e16dad6c29516913092289d544d9a396ee1b2ff3e869d9e09c89dd17624c73a4
linux-headers-6.8.0-155-generic_6.8.0-155.155_amd64.deb a7d743238bd1a665e3fddef1dcc0c2bc01c5f4754f3aadc16c47c5768533e02c
linux-headers-6.8.0-155_6.8.0-155.155_all.deb 8feeaf85114fee3f6f3313ac18f498e50387e43a701e6c10adcfd017ee1e1ca2"
	;;
*)
	echo "ERROR: no package list for GUEST_KVER=$GUEST_KVER (add its files and sha256 here)" >&2
	exit 1
	;;
esac

DIR="$ROOT_DIR/build/guest-kernel/$GUEST_KVER"
ROOT="$DIR/root"
if [ ! -f "$DIR/.unpacked" ]; then
	rm -rf "$ROOT"
	mkdir -p "$DIR/debs" "$ROOT"
	while read -r file sum; do
		[ -n "$file" ] || continue
		deb="$DIR/debs/$file"
		if [ ! -f "$deb" ] || ! echo "$sum  $deb" | sha256sum -c --status; then
			curl -fsSL "$URL/$file" -o "$deb.part"
			echo "$sum  $deb.part" | sha256sum -c --status || { echo "ERROR: $file: sha256 mismatch" >&2; exit 1; }
			mv "$deb.part" "$deb"
		fi
		x="$DIR/x"
		rm -rf "$x"; mkdir -p "$x"
		(cd "$x" && ar x "$deb")
		data=$(ls "$x"/data.tar*)	# plain data.tar in Ubuntu's kernel packages, compressed in others
		tar -xf "$data" -C "$ROOT"
		rm -rf "$x"
	done <<< "$PKGS"
	touch "$DIR/.unpacked"
fi

GUEST_KERNEL="$ROOT/boot/vmlinuz-$GUEST_KVER"
GUEST_KDIR="$ROOT/usr/src/linux-headers-$GUEST_KVER"
GUEST_MODULES="$ROOT/lib/modules/$GUEST_KVER"
for p in "$GUEST_KERNEL" "$GUEST_KDIR/Makefile" "$GUEST_MODULES/kernel"; do
	[ -e "$p" ] || { echo "ERROR: $p missing after unpacking" >&2; exit 1; }
done
echo "GUEST_KERNEL=$GUEST_KERNEL"
echo "GUEST_KDIR=$GUEST_KDIR"
echo "GUEST_MODULES=$GUEST_MODULES"
