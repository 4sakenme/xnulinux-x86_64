// SPDX-License-Identifier: GPL-2.0-only
/*
 * Foreign kernel interface, x86_64 (Ring 0) backend.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/desc.h>
#include <asm/fpu/api.h>
#include <asm/msr.h>
#include <asm/page.h>
#include <asm/processor.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>
#include <asm/tsc.h>

#define FKI_X86_MAX_CPUS 512

/* Shared with fki_idt_x86_64.S */
u64 fki_x86_linux_gs[FKI_X86_MAX_CPUS];
u64 fki_x86_xnu_gs[FKI_X86_MAX_CPUS];
static u64 fki_x86_linux_fs[FKI_X86_MAX_CPUS];
static u64 fki_x86_linux_kgs[FKI_X86_MAX_CPUS];
static u64 fki_x86_linux_xcr0[FKI_X86_MAX_CPUS];

static inline u64 fki_xgetbv0(void)
{
	u32 lo, hi;
	asm volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	return ((u64)hi << 32) | lo;
}

static inline void fki_xsetbv0(u64 val)
{
	u32 lo = (u32)val, hi = (u32)(val >> 32);
	asm volatile("xsetbv" :: "a"(lo), "d"(hi), "c"(0));
}
struct desc_ptr fki_x86_orig_idtr;
struct desc_ptr fki_x86_shadow_idtr;
/*
 * The shadow IDT as each CPU loads it: its limit is 0x1000 plus the CPU's number, as XNU sets each CPU's own IDT
 * (cpu_desc_load in osfmk/i386/mp_desc.c). User space reads the CPU number from there with SIDT: libdispatch's
 * per-CPU allocator magazines are indexed by the limit's low 12 bits, and with Linux's limit (0xfff) every process
 * looked for magazine 4095, 32 GB past its heap, and died of SIGSEGV. The CPU never reads past vector 255, so the
 * larger limit changes nothing else. 16 bytes each, the descriptor at offset 6 (fki_idt_x86_64.S loads it by index).
 */
struct fki_x86_idtr_slot {
	u16 pad[3];
	struct desc_ptr d;
} __packed __aligned(16);
struct fki_x86_idtr_slot fki_x86_shadow_idtr_cpu[FKI_X86_MAX_CPUS];
static_assert(sizeof(struct fki_x86_idtr_slot) == 16, "fki_idt_x86_64.S indexes fki_x86_shadow_idtr_cpu by cpu << 4");

static inline const struct desc_ptr *fki_x86_cpu_shadow_idtr(int cpu)
{
	return (cpu >= 0 && cpu < FKI_X86_MAX_CPUS) ? &fki_x86_shadow_idtr_cpu[cpu].d : &fki_x86_shadow_idtr;
}
unsigned long fki_x86_orig_handlers[32];
int (*fki_x86_fault_cb)(unsigned long far, unsigned long esr, void *regs);

extern const unsigned long fki_idt_vec_table[32];

static gate_desc fki_shadow_idt[256] __aligned(16);
static unsigned long fki_fault_lo, fki_fault_hi;

unsigned long fki_caps(void)
{
	return FKI_CAP_EXEC_ONLY;
}
EXPORT_SYMBOL(fki_caps);

int fki_cpu_id(void)
{
	return smp_processor_id();
}
EXPORT_SYMBOL(fki_cpu_id);

/*
 * Out-of-tree symbol resolution via kprobe on kallsyms_lookup_name.
 */
typedef int (*set_memory_fn)(unsigned long addr, int numpages);
typedef struct page *(*alloc_contig_fn)(unsigned long nr_pages, gfp_t gfp, int nid, nodemask_t *nodemask);
typedef void (*free_contig_fn)(unsigned long pfn, unsigned long nr_pages);
static alloc_contig_fn p_alloc_contig;
static free_contig_fn p_free_contig;
struct cma;
static struct cma **p_cma_area;
static struct page *(*p_cma_alloc)(struct cma *, unsigned long, unsigned int, bool);
static bool (*p_cma_release)(struct cma *, const struct page *, unsigned long);
static set_memory_fn p_set_memory_x, p_set_memory_nx;
static unsigned long p_stext, p_end;

static int fki_resolve(void)
{
	static unsigned long (*lookup)(const char *);
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

	if (p_set_memory_x)
		return 0;
	if (!lookup) {
		if (register_kprobe(&kp))
			return -ENOENT;
		lookup = (void *)kp.addr;
		unregister_kprobe(&kp);
	}
	p_set_memory_x = (set_memory_fn)lookup("set_memory_x");
	p_set_memory_nx = (set_memory_fn)lookup("set_memory_nx");
	p_alloc_contig = (alloc_contig_fn)lookup("alloc_contig_pages_noprof");
	if (!p_alloc_contig)
		p_alloc_contig = (alloc_contig_fn)lookup("alloc_contig_pages");
	p_free_contig = (free_contig_fn)lookup("free_contig_range");
	p_cma_area = (struct cma **)lookup("dma_contiguous_default_area");
	p_cma_alloc = (void *)lookup("cma_alloc");
	p_cma_release = (void *)lookup("cma_release");
	p_stext = lookup("_stext");
	p_end = lookup("_end");
	return p_set_memory_x && p_set_memory_nx ? 0 : -ENOENT;
}

int fki_region_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	void *va;
	int err;

	err = fki_resolve();
	if (err)
		return err;
	va = vzalloc(n << PAGE_SHIFT);
	if (!va)
		return -ENOMEM;
	err = p_set_memory_x((unsigned long)va, n);
	if (err) {
		vfree(va);
		return err;
	}
	r->va = va;
	r->pa = page_to_phys(vmalloc_to_page(va));
	r->size = n << PAGE_SHIFT;
	r->handle = NULL;
	return 0;
}
EXPORT_SYMBOL(fki_region_alloc);

void fki_region_free(struct fki_region *r)
{
	p_set_memory_nx((unsigned long)r->va, r->size >> PAGE_SHIFT);
	vfree(r->va);
}
EXPORT_SYMBOL(fki_region_free);

void fki_fpsimd_forget(void)
{
	kernel_fpu_begin();
	kernel_fpu_end();
}

static __always_inline u64 x86_rdgsbase(void)
{
	u64 v;
	rdmsrq(MSR_GS_BASE, v);
	return v;
}

static __always_inline void x86_wrgsbase(u64 v)
{
	wrmsrq(MSR_GS_BASE, v);
}

unsigned long fki_enter(const struct fki_pac_keys *foreign, struct fki_pac_keys *saved)
{
	unsigned long flags;
	int cpu;

	(void)foreign;
	(void)saved;
	fki_fpsimd_forget();
	preempt_disable();
	local_irq_save(flags);
	cpu = smp_processor_id();
	if (cpu < FKI_X86_MAX_CPUS) {
		fki_x86_linux_gs[cpu] = x86_rdgsbase();
		fki_x86_xnu_gs[cpu] = fki_x86_linux_gs[cpu];
		rdmsrq(MSR_FS_BASE, fki_x86_linux_fs[cpu]);
		rdmsrq(MSR_KERNEL_GS_BASE, fki_x86_linux_kgs[cpu]);
		if (native_read_cr4() & X86_CR4_OSXSAVE)
			fki_x86_linux_xcr0[cpu] = fki_xgetbv0();
	}
	load_idt(fki_x86_cpu_shadow_idtr(cpu));
	return flags;
}
EXPORT_SYMBOL(fki_enter);

void fki_leave(unsigned long cookie, const struct fki_pac_keys *saved)
{
	int cpu = smp_processor_id();

	(void)saved;
	load_idt(&fki_x86_orig_idtr);
	if (cpu < FKI_X86_MAX_CPUS) {
		x86_wrgsbase(fki_x86_linux_gs[cpu]);
		wrmsrq(MSR_FS_BASE, fki_x86_linux_fs[cpu]);
		wrmsrq(MSR_KERNEL_GS_BASE, fki_x86_linux_kgs[cpu]);
		if ((native_read_cr4() & X86_CR4_OSXSAVE) && fki_x86_linux_xcr0[cpu])
			fki_xsetbv0(fki_x86_linux_xcr0[cpu]);
	}
	local_irq_restore(cookie);
	preempt_enable();
}
EXPORT_SYMBOL(fki_leave);

int fki_pac_swap(const struct fki_pac_keys *load, struct fki_pac_keys *save)
{
	(void)load;
	(void)save;
	return 0;
}
EXPORT_SYMBOL(fki_pac_swap);

fki_u64 fki_x86_cr3_read(void)
{
	return (fki_u64)__read_cr3();
}
EXPORT_SYMBOL(fki_x86_cr3_read);

void fki_x86_cr3_write(fki_u64 cr3)
{
	/* Clear bit 63 (NOFLUSH = 0) so PCID TLB entries are invalidated cleanly. */
	write_cr3((unsigned long)(cr3 & ~(1ULL << 63)));
}
EXPORT_SYMBOL(fki_x86_cr3_write);

fki_u64 fki_x86_gs_read(void)
{
	return (fki_u64)x86_rdgsbase();
}
EXPORT_SYMBOL(fki_x86_gs_read);

void fki_x86_gs_write(fki_u64 gs)
{
	/*
	 * Must NOT touch %gs (e.g. smp_processor_id()) because this is called
	 * during world-switch before Linux's GSBASE is restored.
	 */
	wrmsrq(MSR_GS_BASE, (u64)gs);
}
EXPORT_SYMBOL(fki_x86_gs_write);

/*
 * Linux's XCR0 for Linux code reached from XNU's world (a host call), which XNU has left with its own: that code, and
 * the interrupts and softirqs it lets in, may use any state component Linux enabled (AVX-512's blake2s for the RNG
 * took #UD under XNU's). Returns XNU's XCR0 for fki_x86_xcr0_write on the way back, 0 when there is nothing to swap.
 * Called with Linux's GS_BASE back.
 */
fki_u64 fki_x86_xcr0_to_linux(void)
{
	int cpu = raw_smp_processor_id();
	u64 xnu;

	if (!(native_read_cr4() & X86_CR4_OSXSAVE) || cpu >= FKI_X86_MAX_CPUS || !fki_x86_linux_xcr0[cpu])
		return 0;
	xnu = fki_xgetbv0();
	if (xnu != fki_x86_linux_xcr0[cpu])
		fki_xsetbv0(fki_x86_linux_xcr0[cpu]);
	return xnu;
}
EXPORT_SYMBOL(fki_x86_xcr0_to_linux);

void fki_x86_xcr0_write(fki_u64 xcr0)
{
	if (xcr0 && fki_xgetbv0() != xcr0)
		fki_xsetbv0(xcr0);
}
EXPORT_SYMBOL(fki_x86_xcr0_write);

fki_u64 fki_x86_fs_read(void)
{
	u64 v;
	rdmsrq(MSR_FS_BASE, v);
	return (fki_u64)v;
}
EXPORT_SYMBOL(fki_x86_fs_read);

void fki_x86_fs_write(fki_u64 fs)
{
	wrmsrq(MSR_FS_BASE, (u64)fs);
}
EXPORT_SYMBOL(fki_x86_fs_write);

fki_u64 fki_counter_frequency(void)
{
	return (fki_u64)tsc_khz * 1000ULL;
}
EXPORT_SYMBOL(fki_counter_frequency);

fki_u64 fki_counter(void)
{
	return (fki_u64)rdtsc_ordered();
}
EXPORT_SYMBOL(fki_counter);

/* ---- foreign kernel faults ---- */

struct fki_x86_idt_stack {
	unsigned long rdi;
	unsigned long rdx;
	unsigned long rcx;
	unsigned long rax;
	unsigned long slot;
	unsigned long hw[6];	/* [err], rip, cs, rflags, rsp, ss */
};

struct fki_x86_user_frame *fki_x86_user_frame_ptr;
int fki_x86_in_user;
unsigned long fki_x86_user_kstack;
unsigned long fki_x86_user_scratch;
extern void fki_x86_user_enter_asm(struct fki_x86_user_frame *u);
extern void fki_x86_syscall_entry(void);
extern void fki_x86_user_exit_fault_asm(void);

int fki_x86_exc_dispatch(unsigned int vec, unsigned int has_err, struct fki_x86_idt_stack *st);
int fki_x86_exc_dispatch(unsigned int vec, unsigned int has_err, struct fki_x86_idt_stack *st)
{
	int (*cb)(unsigned long, unsigned long, void *) = READ_ONCE(fki_x86_fault_cb);
	unsigned long rip = has_err ? st->hw[1] : st->hw[0];
	unsigned long err = has_err ? st->hw[0] : 0;
	unsigned long cr2 = (vec == 14) ? read_cr2() : 0;
	struct pt_regs regs;

	if (READ_ONCE(fki_x86_in_user) && fki_x86_user_frame_ptr) {
		unsigned long cs = has_err ? st->hw[2] : st->hw[1];
		if ((cs & 3) == 3) {
			struct fki_x86_user_frame *u = fki_x86_user_frame_ptr;
			u->rax = st->rax;
			u->rcx = st->rcx;
			u->rdx = st->rdx;
			u->rdi = st->rdi;
			u->rip = rip;
			u->rflags = has_err ? st->hw[3] : st->hw[2];
			u->rsp = has_err ? st->hw[4] : st->hw[3];
			u->exit_reason = 2;
			u->vec = vec;
			u->err = err;
			u->cr2 = cr2;
			if (has_err) {
				st->hw[1] = (unsigned long)fki_x86_user_exit_fault_asm;
				st->hw[2] = __KERNEL_CS;
				st->hw[3] = 0x2;
				st->hw[4] = fki_x86_user_kstack;
				st->hw[5] = __KERNEL_DS;
			} else {
				st->hw[0] = (unsigned long)fki_x86_user_exit_fault_asm;
				st->hw[1] = __KERNEL_CS;
				st->hw[2] = 0x2;
				st->hw[3] = fki_x86_user_kstack;
				st->hw[4] = __KERNEL_DS;
			}
			return 0;
		}
	}

	if (!cb)
		return 1;
	if ((cr2 < fki_fault_lo || cr2 >= fki_fault_hi) &&
	    (rip < fki_fault_lo || rip >= fki_fault_hi) &&
	    rip >= 0x1000 && !(vec == 14 && cr2 == rip))
		return 1;

	memset(&regs, 0, sizeof(regs));
	regs.ip = rip;
	regs.ax = st->rax;
	regs.cx = st->rcx;
	regs.dx = st->rdx;
	regs.di = st->rdi;
	regs.orig_ax = err;
	regs.sp = has_err ? st->hw[4] : st->hw[3];

	if (cb(cr2, ((unsigned long)vec << 32) | err, &regs) != 0)
		return 1;

	/* Handler may update RAX (e.g. EFAULT) and redirect IP (e.g. copyio recovery). */
	st->rax = regs.ax;
	if (has_err)
		st->hw[1] = regs.ip;
	else
		st->hw[0] = regs.ip;
	return 0;
}

unsigned long fki_regs_pc(void *regs) { return ((struct pt_regs *)regs)->ip; }
EXPORT_SYMBOL(fki_regs_pc);
unsigned long fki_regs_lr(void *regs) { return 0; }
EXPORT_SYMBOL(fki_regs_lr);
unsigned long fki_regs_pstate(void *regs) { return ((struct pt_regs *)regs)->flags; }
EXPORT_SYMBOL(fki_regs_pstate);
void fki_regs_set_pc(void *regs, unsigned long pc) { ((struct pt_regs *)regs)->ip = pc; }
EXPORT_SYMBOL(fki_regs_set_pc);
void fki_regs_set_reg(void *regs, unsigned int n, unsigned long v)
{
	struct pt_regs *r = regs;
	switch (n) {
	case 0: r->ax = v; break;
	case 1: r->di = v; break;
	case 2: r->si = v; break;
	case 3: r->dx = v; break;
	default: break;
	}
}
EXPORT_SYMBOL(fki_regs_set_reg);
unsigned long fki_regs_reg(void *regs, unsigned int n)
{
	struct pt_regs *r = regs;
	switch (n) {
	case 0: return r->ax;
	case 1: return r->di;
	case 2: return r->si;
	case 3: return r->dx;
	case 4: return r->bp;
	case 5: return r->sp;
	case 6: return r->cx;
	case 7: return r->bx;
	case 8: return r->r15;
	case 9: return r->r14;
	case 10: return r->r13;
	case 11: return r->r12;
	default: return 0;
	}
}
EXPORT_SYMBOL(fki_regs_reg);

int fki_fault_register(unsigned long lo, unsigned long hi, int (*handler)(unsigned long far, unsigned long esr, void *regs))
{
	if (READ_ONCE(fki_x86_fault_cb))
		return -EBUSY;
	fki_fault_lo = lo;
	fki_fault_hi = hi;
	WRITE_ONCE(fki_x86_fault_cb, handler);
	return 0;
}
EXPORT_SYMBOL(fki_fault_register);

void fki_fault_unregister(void)
{
	WRITE_ONCE(fki_x86_fault_cb, NULL);
}
EXPORT_SYMBOL(fki_fault_unregister);

fki_u64 fki_phys_peek(fki_u64 pa)
{
	if (!pfn_valid(PHYS_PFN(pa)))
		return ~0ULL;
	return READ_ONCE(*(u64 *)phys_to_virt(pa & ~7ULL));
}
EXPORT_SYMBOL(fki_phys_peek);

int fki_probe_read(void *dst, const void *src, unsigned long n)
{
	return copy_from_kernel_nofault(dst, src, n) ? -1 : 0;
}
EXPORT_SYMBOL(fki_probe_read);

/* ---- contiguous memory and XNU kernel window ---- */

static unsigned long carve_base, carve_mb, reserve_mb;
module_param(carve_base, ulong, 0444);
module_param(carve_mb, ulong, 0444);
module_param(reserve_mb, ulong, 0444);
static struct page *resv_pg;
static unsigned long resv_cnt;
static bool resv_used, carve_used;

static void fki_reserve(void)
{
	unsigned long cnt = ALIGN(reserve_mb << 20, SZ_2M) >> PAGE_SHIFT;

	if (carve_mb)
		pr_info("fki: %lu MiB at %#lx for the foreign kernel's DRAM (outside the host's memory)\n", carve_mb, carve_base);
	if (!reserve_mb || fki_resolve() || !p_cma_area || !*p_cma_area || !p_cma_alloc)
		return;
	resv_pg = p_cma_alloc(*p_cma_area, cnt, get_order(SZ_2M), true);
	if (resv_pg)
		resv_cnt = cnt;
	pr_info("fki: %lu MiB for the foreign kernel's DRAM %s\n", reserve_mb, resv_pg ? "reserved" : "NOT reserved (CMA)");
}

static int fki_carve_check(unsigned long base, unsigned long len)
{
	unsigned long end = base + len;

	if (end < base) {
		pr_err("fki: carve-out [%#lx, %#lx) overflows physical address space\n", base, end);
		return -EINVAL;
	}
	if (region_intersects(base, len, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps IORESOURCE_SYSTEM_RAM; refusing to map\n", base, end);
		return -EBUSY;
	}
	if (region_intersects(base, len, IORESOURCE_MEM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps busy/reserved IORESOURCE_MEM; refusing to map\n", base, end);
		return -EBUSY;
	}
	return 0;
}

int fki_contig_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long n = 1;
	struct page *pg;
	int err = fki_resolve();

	if (err)
		return err;
	if (carve_mb && !carve_used && ALIGN(size, SZ_2M) <= carve_mb << 20 && !(carve_base & (SZ_2M - 1))) {
		unsigned long clen = ALIGN(size, SZ_2M);
		void *va;

		err = fki_carve_check(carve_base, clen);
		if (err)
			return err;
		va = memremap(carve_base, clen, MEMREMAP_WB);
		if (va) {
			carve_used = true;
			r->va = va;
			r->size = clen;
			memset(r->va, 0, r->size);
			r->pa = carve_base;
			r->handle = (void *)4UL;
			return 0;
		}
		pr_warn("fki: carve-out at %#lx not mappable\n", carve_base);
	}
	if (resv_pg && !resv_used && ALIGN(size, SZ_2M) >> PAGE_SHIFT <= resv_cnt) {
		resv_used = true;
		r->va = page_address(resv_pg);
		r->size = ALIGN(size, SZ_2M);
		memset(r->va, 0, r->size);
		r->pa = page_to_phys(resv_pg);
		r->handle = (void *)((unsigned long)resv_pg | 2);
		return 0;
	}
	if (size >= (64UL << 20) && p_cma_area && *p_cma_area && p_cma_alloc && p_cma_release) {
		unsigned long cnt = ALIGN(size, SZ_2M) >> PAGE_SHIFT;
		pg = p_cma_alloc(*p_cma_area, cnt, get_order(SZ_2M), true);
		if (pg) {
			r->va = page_address(pg);
			memset(r->va, 0, cnt << PAGE_SHIFT);
			r->pa = page_to_phys(pg);
			r->size = cnt << PAGE_SHIFT;
			r->handle = (void *)((unsigned long)pg | 1);
			return 0;
		}
	}
	if (!p_alloc_contig)
		return -ENOENT;
	while ((n << PAGE_SHIFT) < size)
		n <<= 1;
	pg = p_alloc_contig(n, GFP_KERNEL | __GFP_NOWARN, numa_node_id(), NULL);
	if (!pg)
		return -ENOMEM;
	r->va = page_address(pg);
	memset(r->va, 0, n << PAGE_SHIFT);
	r->pa = page_to_phys(pg);
	r->size = n << PAGE_SHIFT;
	r->handle = pg;
	return 0;
}
EXPORT_SYMBOL(fki_contig_alloc);

void fki_contig_free(struct fki_region *r)
{
	if ((unsigned long)r->handle == 4) {
		memunmap(r->va);
		carve_used = false;
		return;
	}
	if ((unsigned long)r->handle & 2) {
		resv_used = false;
		return;
	}
	if ((unsigned long)r->handle & 1) {
		p_cma_release(*p_cma_area, (struct page *)((unsigned long)r->handle & ~1UL), r->size >> PAGE_SHIFT);
		return;
	}
	if (p_free_contig)
		p_free_contig(page_to_pfn((struct page *)r->handle), r->size >> PAGE_SHIFT);
}
EXPORT_SYMBOL(fki_contig_free);

/*
 * Return the PDPT table (L1 equivalent) for va in the current CR3 PML4.
 * Window descriptors are kept non-global (_PAGE_GLOBAL cleared) and flushed
 * with CR3 NOFLUSH=0 so they never leak across CR3 switches.
 */
/*
 * The PML4 that holds the top 256 TiB, where XNU's windows go. With 4-level paging it is the CR3 table itself;
 * with 5-level paging (CR4.LA57, which Linux turns on wherever the CPU has it) CR3 holds a PML5 and this is the
 * table under its last entry, shared by every process.
 */
static u64 *fki_top_pml4(void)
{
	u64 *t = phys_to_virt(__read_cr3() & 0x000ffffffffff000ULL);

	if (__read_cr4() & X86_CR4_LA57) {
		u64 e = READ_ONCE(t[511]);

		if (!(e & 1))
			return NULL;
		t = phys_to_virt(e & 0x000ffffffffff000ULL);
	}
	return t;
}

int fki_x86_la57(void)
{
	return !!(__read_cr4() & X86_CR4_LA57);
}
EXPORT_SYMBOL(fki_x86_la57);

int fki_window_l1(unsigned long va, unsigned long long **l1_va, fki_u64 *l1_pa)
{
	u64 *pml4 = fki_top_pml4();
	u64 e;

	if (!pml4)
		return -ENOENT;
	e = READ_ONCE(pml4[(va >> 39) & 511]);

	if (!(e & 1))
		return -ENOENT;
	*l1_pa = e & 0x000ffffffffff000ULL;
	*l1_va = phys_to_virt(*l1_pa);
	return 0;
}
EXPORT_SYMBOL(fki_window_l1);

void fki_window_set(unsigned long long *slot, fki_u64 desc)
{
	/* Never set _PAGE_GLOBAL (bit 8) on XNU window entries. */
	if (desc)
		desc &= ~(1ULL << 8);
	WRITE_ONCE(*slot, desc);
	write_cr3(__read_cr3() & ~(1ULL << 63));
}
EXPORT_SYMBOL(fki_window_set);

int fki_x86_pml4_set(unsigned int idx, fki_u64 desc)
{
	u64 *pml4 = fki_top_pml4();

	if (idx >= 512 || !pml4)
		return -EINVAL;
	if (desc && pml4[idx])
		return -EBUSY;
	if (desc)
		desc &= ~(1ULL << 8);
	WRITE_ONCE(pml4[idx], desc);
	write_cr3(__read_cr3() & ~(1ULL << 63));
	return 0;
}
EXPORT_SYMBOL(fki_x86_pml4_set);

void fki_x86_pml4_copy_kernel(void *dst_pml4)
{
	u64 *src = fki_top_pml4();
	u64 *dst = dst_pml4;
	int i;

	for (i = 0; i < 256; i++)
		dst[i] = 0;
	for (i = 256; i < 512; i++)
		dst[i] = src ? READ_ONCE(src[i]) : 0;
}
EXPORT_SYMBOL(fki_x86_pml4_copy_kernel);

/*
 * With 5-level paging, give an XNU PML4 the PML5 that CR3 must hold. XNU's addresses all fit 4-level paging:
 * user space sits under PML5[0] and the kernel half under PML5[511], so both entries point at the one PML4,
 * as the CR3 table did with 4-level paging. Linux's other kernel ranges (direct map, vmalloc, vmemmap) live in
 * PML5[256..510] with 5-level paging and are copied, so interrupts and hooks taken on XNU's CR3 still find them.
 */
void fki_x86_pml5_fill(void *dst_pml5, fki_u64 pml4_pa)
{
	u64 *src = phys_to_virt(__read_cr3() & 0x000ffffffffff000ULL);
	u64 *dst = dst_pml5;
	int i;

	for (i = 1; i < 256; i++)
		dst[i] = 0;
	for (i = 256; i < 511; i++)
		dst[i] = READ_ONCE(src[i]);
	dst[0] = pml4_pa | 7ULL;	/* P|RW|US: the PML4 entries below decide who may use what */
	dst[511] = pml4_pa | 7ULL;
}
EXPORT_SYMBOL(fki_x86_pml5_fill);

int fki_x86_run_user(struct fki_x86_user_frame *u)
{
	u64 saved_lstar, saved_fmask, saved_gs;
	unsigned long saved_cr4;
	struct desc_ptr saved_idtr;

	if (!u)
		return -EINVAL;
	saved_cr4 = __read_cr4();
	if (saved_cr4 & X86_CR4_UMIP)
		asm volatile("mov %0, %%cr4" :: "r"(saved_cr4 & ~X86_CR4_UMIP) : "memory");
	store_idt(&saved_idtr);
	rdmsrq(MSR_GS_BASE, saved_gs);
	rdmsrq(MSR_LSTAR, saved_lstar);
	rdmsrq(MSR_SYSCALL_MASK, saved_fmask);
	wrmsrq(MSR_LSTAR, (u64)fki_x86_syscall_entry);
	wrmsrq(MSR_SYSCALL_MASK, 0x4700ULL);
	fki_x86_user_frame_ptr = u;
	WRITE_ONCE(fki_x86_in_user, 1);
	load_idt(fki_x86_cpu_shadow_idtr(smp_processor_id()));
	wrmsrq(MSR_GS_BASE, u->gs_base);
	fki_x86_user_enter_asm(u);
	WRITE_ONCE(fki_x86_in_user, 0);
	fki_x86_user_frame_ptr = NULL;
	load_idt(&saved_idtr);
	wrmsrq(MSR_GS_BASE, saved_gs);
	wrmsrq(MSR_LSTAR, saved_lstar);
	wrmsrq(MSR_SYSCALL_MASK, saved_fmask);
	if (saved_cr4 & X86_CR4_UMIP)
		asm volatile("mov %0, %%cr4" :: "r"(saved_cr4) : "memory");
	return 0;
}
EXPORT_SYMBOL(fki_x86_run_user);

/* ---- Linux-compliant alternate stack ---- */

static void *fki_alt_stack[NR_CPUS];
#define FKI_ALT_STACK_ORDER get_order(2 * THREAD_SIZE)

/* fki_idt_x86_64.S: fn(arg) on the stack below top */
void fki_run_on_stack(void (*fn)(void *), void *arg, void *top);

/*
 * The foreign kernel's FP/SIMD registers, kept across the Linux code fki_arch_linux_runs runs from inside it. That code
 * can sleep and schedule other tasks (disk I/O, idling, yielding), and Linux loads their FP state on their way back to
 * user mode; it saves nothing of the foreign kernel's (fki_fpsimd_forget told it its own state is saved already), so a
 * thread of the foreign kernel whose state was live came back with another task's vector registers. The area is the
 * upper half of the CPU's alternate stack, which the stack (top at its middle) does not use; zeroed at init, as XRSTOR
 * wants the header it does not write.
 */
static bool fki_x86_xsave;
#define FKI_X86_FP_XMASK 0xe7U	/* x87, SSE, AVX and AVX-512 state: what the foreign kernel uses (not AMX, under XFD) */

static void fki_x86_fp_save(void *area)
{
	if (fki_x86_xsave)
		asm volatile("xsave64 (%0)" :: "r"(area), "a"(FKI_X86_FP_XMASK), "d"(0) : "memory");
	else
		asm volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}

static void fki_x86_fp_restore(void *area)
{
	if (fki_x86_xsave)
		asm volatile("xrstor64 (%0)" :: "r"(area), "a"(FKI_X86_FP_XMASK), "d"(0) : "memory");
	else
		asm volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}

void fki_arch_linux_runs(void (*fn)(void *), void *arg)
{
	unsigned long flags;
	unsigned long sp;
	int cpu = smp_processor_id();

	local_save_flags(flags);
	asm volatile("movq %%rsp, %0" : "=r"(sp));
	if (sp >= (unsigned long)current->stack && sp < (unsigned long)current->stack + THREAD_SIZE) {
		fn(arg);
	} else {
		void *fp = (char *)fki_alt_stack[cpu] + THREAD_SIZE;

		fki_x86_fp_save(fp);
		fki_run_on_stack(fn, arg, fp);
		fki_x86_fp_restore(fp);
	}
	local_irq_restore(flags);
}

/*
 * The shadow IDT stubs (fki_idt_x86_64.S), xnu.ko's world.S and XNU (linux64_cpu_slot) find their CPU as vgetcpu
 * does without RDTSCP: LSL on Linux's CPUNODE segment, whose limit is the CPU number. XNU keeps Linux's GDT, and
 * world.S and XNU use the selector's value (0x7b) as a constant.
 */
static_assert(__CPUNODE_SEG == 0x7b, "xnu.ko's world.S and XNU's linux64_cpu_slot use 0x7b for __CPUNODE_SEG");

static void fki_read_apic_id(void *p)
{
	unsigned int eax = 1, ebx = 0, ecx = 0, edx = 0;

	asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
	*(u64 *)p = (u64)(ebx >> 24);
}

int fki_cpu_mpidr(int cpu, fki_u64 *mpidr)
{
	u64 v = 0;
	int err;

	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	err = smp_call_function_single(cpu, fki_read_apic_id, &v, 1);
	*mpidr = v;
	return err;
}
EXPORT_SYMBOL(fki_cpu_mpidr);

/* ---- EL0-host primitives (unsupported on Ring 0 x86_64) ---- */

int fki_kmem_alloc(unsigned long size, unsigned long high_va, fki_u64 pa_base, struct fki_region *r) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alloc);
void fki_kmem_free(struct fki_region *r) {}
EXPORT_SYMBOL(fki_kmem_free);
int fki_high_map(unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_high_map);
void fki_high_unmap(unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_high_unmap);
void fki_high_flush(void) {}
EXPORT_SYMBOL(fki_high_flush);
int fki_high_txn_begin(unsigned long va, unsigned long size, void **handle_out)
{
	if (handle_out)
		*handle_out = NULL;
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(fki_high_txn_begin);
void fki_high_txn_restore(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_restore);
void fki_high_txn_end(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_end);
int fki_high_read_u64x2(unsigned long va, fki_u64 *out0, fki_u64 *out1) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_high_read_u64x2);
void fki_icache_flush(unsigned long va, unsigned long size)
{
	(void)va;
	(void)size;
	mb();
}
EXPORT_SYMBOL(fki_icache_flush);

void *fki_as_create(void) { return NULL; }
EXPORT_SYMBOL(fki_as_create);
void fki_as_destroy(void *as) {}
EXPORT_SYMBOL(fki_as_destroy);
int fki_as_map(void *as, unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_as_map);
void fki_as_unmap(void *as, unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_as_unmap);
void fki_as_flush(void *as) {}
EXPORT_SYMBOL(fki_as_flush);
void *fki_utcb_create(void *as) { return NULL; }
EXPORT_SYMBOL(fki_utcb_create);
void fki_utcb_destroy(void *utcb) {}
EXPORT_SYMBOL(fki_utcb_destroy);
int fki_utcb_set_as(void *utcb, void *as) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_as);
int fki_utcb_set_pac(void *utcb, const struct fki_pac_keys *keys) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_pac);
int fki_utcb_run(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_run);
int fki_utcb_resume(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_resume);
int fki_utcb_sync_regs(void *utcb, struct fki_utcb_regs *regs) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_sync_regs);
int fki_utcb_fpu_read(void *utcb, void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_read);
int fki_utcb_fpu_write(void *utcb, const void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_write);

/* ---- arch init / exit ---- */

static void fki_free_alt_stacks(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		if (fki_alt_stack[cpu])
			free_pages((unsigned long)fki_alt_stack[cpu], FKI_ALT_STACK_ORDER);
		fki_alt_stack[cpu] = NULL;
	}
}

static void fki_init_shadow_idt(void)
{
	const gate_desc *orig;
	int i;

	store_idt(&fki_x86_orig_idtr);
	orig = (const gate_desc *)fki_x86_orig_idtr.address;
	memcpy(fki_shadow_idt, orig, min_t(size_t, sizeof(fki_shadow_idt), fki_x86_orig_idtr.size + 1));

	for (i = 0; i < 32; i++) {
		unsigned long h = fki_idt_vec_table[i];
		fki_x86_orig_handlers[i] = gate_offset(&orig[i]);
		fki_shadow_idt[i].offset_low = (u16)h;
		fki_shadow_idt[i].offset_middle = (u16)(h >> 16);
		fki_shadow_idt[i].offset_high = (u32)(h >> 32);
	}
	fki_x86_shadow_idtr.size = fki_x86_orig_idtr.size;
	fki_x86_shadow_idtr.address = (unsigned long)fki_shadow_idt;
	for (i = 0; i < FKI_X86_MAX_CPUS; i++) {
		fki_x86_shadow_idtr_cpu[i].d.size = 0x1000 + i;
		fki_x86_shadow_idtr_cpu[i].d.address = (unsigned long)fki_shadow_idt;
	}
}

int fki_arch_init(void)
{
	int cpu;


	if (boot_cpu_has(X86_FEATURE_IBT)) {
		u64 cet = 0;

		rdmsrq(MSR_IA32_S_CET, cet);
		if (cet & CET_ENDBR_EN) {
			pr_err("fki: kernel IBT is enabled; boot with ibt=off\n");
			return -EOPNOTSUPP;
		}
	}

	for_each_possible_cpu(cpu) {
		struct page *pg = alloc_pages(GFP_KERNEL, FKI_ALT_STACK_ORDER);

		if (!pg) {
			fki_free_alt_stacks();
			return -ENOMEM;
		}
		fki_alt_stack[cpu] = page_address(pg);
		memset((char *)fki_alt_stack[cpu] + THREAD_SIZE, 0, THREAD_SIZE);
	}
	fki_x86_xsave = boot_cpu_has(X86_FEATURE_XSAVE) && (native_read_cr4() & X86_CR4_OSXSAVE);
	fki_init_shadow_idt();
	fki_reserve();
	return 0;
}

void fki_arch_exit(void)
{
	if (resv_pg && !resv_used)
		p_cma_release(*p_cma_area, resv_pg, resv_cnt);
	fki_free_alt_stacks();
}
