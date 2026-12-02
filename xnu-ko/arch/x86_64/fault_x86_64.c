// SPDX-License-Identifier: APSL-2.0
/*
 * Fault handler for hosted XNU x86_64 (Shadow IDT -> fki_x86_exc_dispatch -> here).
 * Handles copyin/copyout EFAULT recovery, UBSan soft traps, and clean abort with
 * Mach-O symbolization so Linux never oopses on an XNU kernel fault.
 */
#include "xnu_x86_64.h"
#include "world.h"

unsigned long (*xnu_kfault_recover)(unsigned long pc, unsigned long far, unsigned long esr);
int (*xnu_kfault)(unsigned long far, unsigned long err);

#define XNU_FAULT_MAX_DEPTH 4

static struct {
	unsigned long far;
	unsigned long err;
	unsigned long pc;
} xnu_deferred[XNU_FAULT_MAX_DEPTH];
static int fault_depth;

static unsigned long deferred_fail_far, deferred_fail_err, deferred_fail_pc;
static int deferred_fail_kr;
static void log_sym(const char *label, u64_t addr);

void xnu_fault_report_deferred(void);
void xnu_fault_report_deferred(void)
{
	if (deferred_fail_kr) {
		xnu_logkv("xnu: deferred #PF failed kr", (u64_t)deferred_fail_kr);
		xnu_logkv("xnu:   cr2", deferred_fail_far);
		xnu_logkv("xnu:   err", deferred_fail_err);
		log_sym("xnu:   rip", deferred_fail_pc);
		deferred_fail_kr = 0;
	}
}

static void log_sym(const char *label, u64_t addr);
unsigned long xnu_fault_deferred(void);
unsigned long xnu_fault_deferred(void)
{
	int idx;
	unsigned long far, err, pc;
	int kr;

	if (fault_depth <= 0 || fault_depth > XNU_FAULT_MAX_DEPTH)
		return (unsigned long)xnu_world_fault_abort;
	idx = fault_depth - 1;
	far = xnu_deferred[idx].far;
	err = xnu_deferred[idx].err;
	pc = xnu_deferred[idx].pc;
	kr = xnu_kfault(far, err);
	fault_depth--;

	if (kr == 0)
		return pc;
	deferred_fail_far = far;
	deferred_fail_err = err;
	deferred_fail_pc = pc;
	deferred_fail_kr = kr;
	return (unsigned long)xnu_world_fault_abort;
}

static void log_sym(const char *label, u64_t addr)
{
	u64_t off = 0;
	const char *sym = macho_addr_to_sym(&xnu_img, addr, &off);

	xnu_logkv(label, addr);
	if (sym) {
		char buf[128];
		char *p = buf;
		const char *pfx = "xnu:     sym ";

		while (*pfx)
			*p++ = *pfx++;
		for (int i = 0; sym[i] && p < buf + sizeof(buf) - 24; i++)
			*p++ = sym[i];
		*p++ = '+';
		*p++ = '0';
		*p++ = 'x';
		for (int i = 28; i >= 0; i -= 4)
			*p++ = "0123456789abcdef"[(off >> i) & 15];
		*p = 0;
		xnu_logs(buf);
	}
}

int xnu_fault_x86_64(unsigned long far, unsigned long esr, void *regs)
{
	unsigned long pc = fki_regs_pc(regs);
	unsigned int vec = (unsigned int)(esr >> 32);
	unsigned int err = (unsigned int)(esr & 0xffffffffU);

	if (!xnu_in_xnu)
		return 1;
	if (vec == 14 && far == pc) {
		unsigned long sp = fki_regs_reg(regs, 5);
		unsigned long *s = (unsigned long *)sp;

		xnu_logkv("xnu: jump to garbage, sp", sp);
		for (int i = 0; i < 12; i++)
			log_sym("xnu:   stk", s[i]);
		return 1;
	}
	if (pc >= 0x1000 && (pc < XNU_X86_KERNEL_BASE || pc >= XNU_X86_VA_HI))
		return 1;

	/* #PF (vec 14): deferred vm_fault resolution in XNU world (kernel or user copyio) */
	if (vec == 14 && xnu_kfault &&
	    (far < 0x0000800000000000ULL || (far >= XNU_X86_KERNEL_BASE && far < XNU_X86_VA_HI))) {
		static unsigned long last_far;
		static unsigned int repeats;

		repeats = (far == last_far) ? repeats + 1 : 0;
		last_far = far;
		if (repeats < 8 && fault_depth < XNU_FAULT_MAX_DEPTH) {
			xnu_deferred[fault_depth].far = far;
			xnu_deferred[fault_depth].err = err;
			xnu_deferred[fault_depth].pc = pc;
			fault_depth++;
			fki_regs_set_pc(regs, (unsigned long)xnu_fault_tramp);
			return 0;
		}
		if (fault_depth >= XNU_FAULT_MAX_DEPTH) {
			xnu_logkv("xnu: #PF fault_depth exceeded", (unsigned long)fault_depth);
			xnu_logkv("xnu:   cr2", far);
			log_sym("xnu:   rip", pc);
		}
	}

	/* copyin/copyout recovery: return EFAULT (14) in RAX and jump to recovery PC. */
	if (xnu_kfault_recover) {
		unsigned long rpc = xnu_kfault_recover(pc, far, esr);
		if (rpc) {
			fki_regs_set_reg(regs, 0, 14); /* EFAULT */
			fki_regs_set_pc(regs, rpc);
			return 0;
		}
	}

	/* #UD (vec 6): UBSan soft trap in XNU kernel code (ud2 = 0x0f 0x0b) */
	if (vec == 6) {
		const unsigned char *ins = (const unsigned char *)pc;
		if (ins[0] == 0x0f && ins[1] == 0x0b) {
			static unsigned long ud_traps;
			if (ud_traps++ < 8)
				log_sym("xnu: UBSan ud2 trap, resuming; rip", pc);
			fki_regs_set_pc(regs, pc + 2);
			return 0;
		}
	}

	xnu_in_xnu = 0;
	xnu_logs("xnu: XNU x86_64 took an unhandled fault; ending the run");
	xnu_logkv("xnu:   vec", vec);
	xnu_logkv("xnu:   err", err);
	xnu_logkv("xnu:   cr2", far);
	log_sym("xnu:   rip", pc);
	{
		unsigned long sp = fki_regs_reg(regs, 5);
		if (sp >= XNU_X86_KERNEL_BASE && sp < XNU_X86_VA_HI && !(sp & 7))
			log_sym("xnu:   ret", *(unsigned long *)sp);
	}
	{
		unsigned long bp = fki_regs_reg(regs, 4);
		for (int i = 0; i < 8 && bp >= XNU_X86_KERNEL_BASE && bp < XNU_X86_VA_HI && !(bp & 7); i++) {
			unsigned long *frame = (unsigned long *)bp;
			unsigned long next_bp = frame[0];
			unsigned long lr = frame[1];
			if (lr < XNU_X86_KERNEL_BASE || lr >= XNU_X86_VA_HI)
				break;
			log_sym("xnu:   bt ", lr);
			if (next_bp <= bp)
				break;
			bp = next_bp;
		}
	}

	fki_regs_set_pc(regs, (unsigned long)xnu_world_fault_abort);
	return 0;
}
