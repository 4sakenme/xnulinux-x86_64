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
unsigned long xnu_last_fault_far;	/* the last #PF address, and whether it has been unmapped since */
int xnu_last_fault_unmapped;

#define XNU_FAULT_MAX_DEPTH 64	/* threads inside a deferred fault at once (vm_fault can block, and another thread can fault meanwhile) */
#define XNU_TRAMP_FRAME 136	/* xnu_fault_tramp's frame: its RIP slot, RFLAGS and 15 registers, below the faulting rsp */

static struct {
	unsigned long far;
	unsigned long err;
	unsigned long pc;
	unsigned long sp;	/* the faulting thread's rsp: the key, as the trampoline's frame lies XNU_TRAMP_FRAME below it */
	int used;
} xnu_deferred[XNU_FAULT_MAX_DEPTH];

static unsigned long deferred_fail_far, deferred_fail_err, deferred_fail_pc;
static int deferred_fail_kr;
#define XNU_FAULT_BT 40
static unsigned long deferred_fail_bt[XNU_FAULT_BT];	/* the faulting code's callers, read while XNU is mapped */
static void log_sym(const char *label, u64_t addr);

/*
 * The faulting code's callers, found by looking through its stack for return addresses (XNU's leaf functions use rbp as an
 * ordinary register, so the frame chain starts nowhere): every kernel text address within 2 KiB of sp.
 */
static void xnu_stack_scan(unsigned long sp, unsigned long *out, int max, int in_linux)
{
	int n = 0;

	for (int i = 0; i < max; i++)
		out[i] = 0;
	if (sp < XNU_X86_KERNEL_BASE || sp >= XNU_X86_VA_HI || (sp & 7))
		return;
	for (int i = 0; i < 256 && n < max; i++) {
		unsigned long a = sp + (unsigned long)i * 8;
		unsigned long v;
		u64_t off = 0;

		if (a >= XNU_X86_VA_HI)
			break;
		if (in_linux) {		/* Linux's fault-safe read: past the stack's top is unmapped */
			if (fki_probe_read(&v, (const void *)a, sizeof(v)))
				break;
		} else {		/* in XNU's world a fault would be taken as XNU's: stay in the page sp is in */
			if ((a & ~0xfffUL) != (sp & ~0xfffUL))
				break;
			v = *(unsigned long *)a;
		}
		if (v >= XNU_X86_KERNEL_BASE && v < XNU_X86_VA_HI && macho_addr_to_sym(&xnu_img, v, &off) && off < 0x8000)
			out[n++] = v;
	}
}

void xnu_fault_report_deferred(void);
void xnu_fault_report_deferred(void)
{
	if (deferred_fail_kr) {
		xnu_logkv("xnu: deferred #PF failed kr", (u64_t)deferred_fail_kr);
		xnu_logkv("xnu:   cr2", deferred_fail_far);
		xnu_logkv("xnu:   err", deferred_fail_err);
		log_sym("xnu:   rip", deferred_fail_pc);
		for (int i = 0; i < XNU_FAULT_BT && deferred_fail_bt[i]; i++)
			log_sym("xnu:   bt ", deferred_fail_bt[i]);
		deferred_fail_kr = 0;
	}
}

static void log_sym(const char *label, u64_t addr);
/*
 * Resolve the fault of the thread whose trampoline frame is at 'frame'. Not the last one recorded: vm_fault can block (a
 * page-in), another thread can fault meanwhile, and this one can resume first; it would take the other's resume address.
 */
unsigned long xnu_fault_deferred(unsigned long frame);
unsigned long xnu_fault_deferred(unsigned long frame)
{
	int idx = -1;
	unsigned long far, err, pc;
	int kr;

	for (int i = 0; i < XNU_FAULT_MAX_DEPTH; i++) {
		if (xnu_deferred[i].used && xnu_deferred[i].sp == frame + XNU_TRAMP_FRAME) {
			idx = i;
			break;
		}
	}
	if (idx < 0)
		return (unsigned long)xnu_world_fault_abort;
	far = xnu_deferred[idx].far;
	err = xnu_deferred[idx].err;
	pc = xnu_deferred[idx].pc;
	kr = xnu_kfault(far, err);
	xnu_deferred[idx].used = 0;

	if (kr == 0)
		return pc;
	/*
	 * Unresolved (a copyin/copyout at an unmapped user address): resume where XNU's recovery table says, as its
	 * kernel_trap does; the copy routine's recovery code returns EFAULT.
	 */
	if (xnu_kfault_recover) {
		unsigned long rpc = xnu_kfault_recover(pc, far, (14UL << 32) | err);

		if (rpc)
			return rpc;
	}
	deferred_fail_far = far;
	deferred_fail_err = err;
	deferred_fail_pc = pc;
	deferred_fail_kr = kr;
	xnu_stack_scan(xnu_deferred[idx].sp, deferred_fail_bt, XNU_FAULT_BT, 0);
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
		static unsigned int repeats;
		static unsigned long last_cr3;
		unsigned long cr3 = fki_x86_cr3_read();

		/*
		 * The same address faulting again and again means vm_fault says it is mapped while the host's tables lack it.
		 * Not when the page was unmapped in between: a process that frees a buffer and gets the same address for the
		 * next one (syslogd receiving one out-of-line message after another) faults there each time, legitimately.
		 */
		repeats = (far == xnu_last_fault_far && cr3 == last_cr3 && !xnu_last_fault_unmapped) ? repeats + 1 : 0;
		xnu_last_fault_far = far;
		last_cr3 = cr3;
		xnu_last_fault_unmapped = 0;
		{
			/* a kernel address XNU thinks is mapped but the host's tables lack: how often, and from where */
			static unsigned int kva_faults;

			if (far >= XNU_X86_KERNEL_BASE) {
				kva_faults++;
				if (kva_faults <= 24 || (kva_faults & (kva_faults - 1)) == 0) {
					xnu_logkv("xnu: kernel-VA #PF deferred, count", kva_faults);
					xnu_logkv("xnu:   cr2", far);
					log_sym("xnu:   at", pc);
				}
			}
		}
		if (repeats < 8) {
			for (int i = 0; i < XNU_FAULT_MAX_DEPTH; i++) {
				if (xnu_deferred[i].used)
					continue;
				xnu_deferred[i].far = far;
				xnu_deferred[i].err = err;
				xnu_deferred[i].pc = pc;
				xnu_deferred[i].sp = fki_regs_reg(regs, 5);
				xnu_deferred[i].used = 1;
				fki_regs_set_pc(regs, (unsigned long)xnu_fault_tramp);
				return 0;
			}
			xnu_logs("xnu: #PF deferred-fault table full");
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
		static const char *const rn[] = { "xnu:   rax", "xnu:   rdi", "xnu:   rsi", "xnu:   rdx", "xnu:   rbp", "xnu:   rsp",
			"xnu:   rcx", "xnu:   rbx", "xnu:   r15", "xnu:   r14", "xnu:   r13", "xnu:   r12" };

		for (unsigned int i = 0; i < 12; i++)
			xnu_logkv(rn[i], fki_regs_reg(regs, i));
		/* the object a register points at, as far as it is XNU memory (what a use-after-free left in it) */
		for (unsigned int r = 8; r < 12; r++) {
			unsigned long p = fki_regs_reg(regs, r);

			unsigned long ow[8];

			if (p >= XNU_X86_KERNEL_BASE && p < XNU_X86_VA_HI && !(p & 7) && !fki_probe_read(ow, (const void *)p, sizeof(ow))) {
				for (int w = 0; w < 8; w++)
					xnu_logkv("xnu:   obj", ow[w]);
				break;
			}
		}
	}
	{
		unsigned long bt[XNU_FAULT_BT];

		xnu_stack_scan(fki_regs_reg(regs, 5), bt, XNU_FAULT_BT, 1);
		for (int i = 0; i < XNU_FAULT_BT && bt[i]; i++)
			log_sym("xnu:   bt ", bt[i]);
	}

	fki_regs_set_pc(regs, (unsigned long)xnu_world_fault_abort);
	return 0;
}
