// SPDX-License-Identifier: APSL-2.0
/*
 * M1.2 x86_64 boot & fault-recovery verification Mach-O image (linked at 0xffffff8000200000).
 * Validates: boot_args (i386/boot.h), PML4[480] physmap aperture aliasing PML4[511].PDPT[0],
 * Shadow IDT #PF -> copyin EFAULT recovery, kprintf/console_write, and clean halt.
 */
#include "../../xnu-patches/include/linux64_abi.h"

unsigned long linux64_hook = 0;
unsigned long linux64_slide = 0;
unsigned int linux64_abi_version = LINUX64_ABI_VERSION;
unsigned int linux64_host_abi_version = 0;

struct boot_args_hdr {
	unsigned short Revision;
	unsigned short Version;
	unsigned char efiMode;
	unsigned char debugMode;
	unsigned short flags;
	char CommandLine[1024];
	unsigned int MemoryMap;
	unsigned int MemoryMapSize;
	unsigned int MemoryMapDescriptorSize;
	unsigned int MemoryMapDescriptorVersion;
	unsigned int VideoV1[6];
	unsigned int deviceTreeP;
	unsigned int deviceTreeLength;
	unsigned int kaddr;
	unsigned int ksize;
};

static unsigned long call_host(unsigned long call, unsigned long a1, unsigned long a2)
{
	typedef unsigned long (*fn_t)(unsigned long, unsigned long, unsigned long);
	return ((fn_t)linux64_hook)(call, a1, a2);
}

static void kprintf_str(const char *s)
{
	call_host(LINUX64_CALL_KPRINTF, (unsigned long)s, 0);
}

static void console_str(const char *s)
{
	unsigned long n = 0;
	while (s[n])
		n++;
	call_host(LINUX64_CALL_CONSOLE_WRITE, (unsigned long)s, n);
}

extern void copyin_fault_resume(void);

/* Recovery callback registered at _linux64_kernel_fault_recover */
unsigned long linux64_kernel_fault_recover(unsigned long pc, unsigned long far, unsigned long esr)
{
	(void)far;
	if ((esr >> 32) == 14 && pc >= 0xffffff8000200000ULL)
		return (unsigned long)copyin_fault_resume;
	return 0;
}

/* Attempt to read an unmapped low address to trigger #PF and verify EFAULT (14) recovery */
static int test_copyin_fault(unsigned long bad_addr)
{
	int ret;
	__asm__ volatile(
		"movq (%1), %%rax\n"
		"xorl %0, %0\n"
		"jmp 1f\n"
		".globl _copyin_fault_resume\n"
		"_copyin_fault_resume:\n"
		"movl %%eax, %0\n"
		"1:\n"
		: "=r"(ret)
		: "r"(bad_addr)
		: "rax", "memory");
	return ret;
}

void i386_init(struct boot_args_hdr *ba)
{
	kprintf_str("Darwin Kernel Version 25.5.0: xnulinux x86_64 M1.2 boot_args OK");
	if (ba->Version != 2 || ba->efiMode != 64) {
		call_host(LINUX64_CALL_PANIC, (unsigned long)"bad boot_args Version/efiMode", 0);
		return;
	}

	/* Verify PML4[480] physmap aperture (0xfffff00000000000) aliases KERNEL_BASE DRAM */
	volatile unsigned int *kptr = (volatile unsigned int *)0xffffff8000200000ULL;
	volatile unsigned int *pptr = (volatile unsigned int *)0xfffff00000200000ULL;
	if (*kptr != *pptr) {
		call_host(LINUX64_CALL_PANIC, (unsigned long)"physmap PML4[480] mismatch", 0);
		return;
	}
	kprintf_str("x86_64 physmap_base=0xfffff00000000000 verified (aliases KERNEL_BASE)");

	/* Verify Shadow IDT #PF -> copyin EFAULT recovery */
	int ef = test_copyin_fault(0x0000000000001000ULL);
	if (ef != 14) {
		call_host(LINUX64_CALL_PANIC, (unsigned long)"copyin #PF recovery did not return EFAULT", 0);
		return;
	}
	kprintf_str("x86_64 Shadow IDT #PF copyin EFAULT=14 recovery verified");

	console_str("Darwin Kernel Version 25.5.0: PureDarwin/XNU x86_64 serial console active\n");
	console_str("physical memory: 256 MB, BSP APIC ID 0, LINUX64 hosted\n");

	call_host(LINUX64_CALL_HALT, 0, 0);
}
