// SPDX-License-Identifier: APSL-2.0
/*
 * Freestanding x86_64 Mach-O smoke test image for xnulinux M1.1.
 * Proves: Mach-O loading, slide/entry, calling XNU functions (_strlen, _crc32),
 * and round-trip upcall into xnu_hook via linux64_hook (LINUX64_CALL_KPRINTF).
 */
#include "../../xnu-patches/include/linux64_abi.h"

unsigned long linux64_hook = 0;
unsigned long linux64_slide = 0;
unsigned int linux64_abi_version = LINUX64_ABI_VERSION;
unsigned int linux64_host_abi_version = 0;

const char version[] = "Darwin Kernel Version 25.0.0: xnulinux x86_64 M1.1 smoke";

unsigned long strlen(const char *s)
{
	unsigned long n = 0;

	while (s[n])
		n++;
	return n;
}

unsigned int crc32(unsigned int crc, const void *buf, unsigned long len)
{
	const unsigned char *p = (const unsigned char *)buf;
	unsigned int c = ~crc;

	for (unsigned long i = 0; i < len; i++) {
		c ^= p[i];
		for (int j = 0; j < 8; j++)
			c = (c >> 1) ^ (0xedb88320U & -(c & 1U));
	}
	return ~c;
}

unsigned long xnu_smoke_entry(unsigned long arg)
{
	typedef unsigned long (*hook_fn)(unsigned long, unsigned long, unsigned long);
	(void)arg;
	if (linux64_hook) {
		hook_fn h = (hook_fn)linux64_hook;
		h(LINUX64_CALL_KPRINTF, (unsigned long)"x86_64 M1.1 upcall hello from Mach-O!", 0);
	}
	return 0;
}
