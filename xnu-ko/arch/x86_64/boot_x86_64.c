// SPDX-License-Identifier: APSL-2.0
/*
 * Bootloader handoff for hosted XNU x86_64 (mode=2).
 * Maps XNU's DRAM at both XNU_X86_PHYSMAP_BASE (PML4[480], below kernel) and
 * XNU_X86_KERNEL_BASE (PML4[511].PDPT[0]), constructs pexpert/i386/boot.h
 * boot_args + EFI MemoryMap + minimal ADT, and enters _vstart / _i386_init.
 */
#include "xnu_x86_64.h"
#include "world.h"
#include "../../xrt.h"
#include "../../adt.h"
#include "../../../xnu-patches/include/linux64_abi.h"

#define BOOT_LINE_LENGTH 1024

struct efi_mem_range {
	u32_t Type;
	u32_t Pad;
	u64_t PhysicalStart;
	u64_t VirtualStart;
	u64_t NumberOfPages;
	u64_t Attribute;
};

struct boot_video_v1 {
	u32_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_video {
	u32_t v_display, v_rowBytes, v_width, v_height, v_depth;
	unsigned char v_rotate;
	unsigned char v_resv_byte[3];
	u32_t v_resv[6];
	u64_t v_baseAddr;
};

struct i386_boot_args {
	unsigned short Revision;
	unsigned short Version;
	unsigned char efiMode;
	unsigned char debugMode;
	unsigned short flags;
	char CommandLine[BOOT_LINE_LENGTH];
	u32_t MemoryMap;
	u32_t MemoryMapSize;
	u32_t MemoryMapDescriptorSize;
	u32_t MemoryMapDescriptorVersion;
	struct boot_video_v1 VideoV1;
	u32_t deviceTreeP;
	u32_t deviceTreeLength;
	u32_t kaddr;
	u32_t ksize;
	u32_t efiRuntimeServicesPageStart;
	u32_t efiRuntimeServicesPageCount;
	u64_t efiRuntimeServicesVirtualPageStart;
	u32_t efiSystemTable;
	u32_t kslide;
	u32_t performanceDataStart;
	u32_t performanceDataSize;
	u32_t keyStoreDataStart;
	u32_t keyStoreDataSize;
	u64_t bootMemStart;
	u64_t bootMemSize;
	u64_t PhysicalMemorySize;
	u64_t FSBFrequency;
	u64_t pciConfigSpaceBaseAddress;
	u32_t pciConfigSpaceStartBusNumber;
	u32_t pciConfigSpaceEndBusNumber;
	u32_t csrActiveConfig;
	u32_t csrCapabilities;
	u32_t boot_SMC_plimit;
	unsigned short bootProgressMeterStart;
	unsigned short bootProgressMeterEnd;
	struct boot_video Video;
	u32_t apfsDataStart;
	u32_t apfsDataSize;
	u64_t KC_hdrs_vaddr;
	u64_t arvRootHashStart, arvRootHashSize;
	u64_t arvManifestStart, arvManifestSize;
	u64_t bsARVRootHashStart, bsARVRootHashSize;
	u64_t bsARVManifestStart, bsARVManifestSize;
	u32_t __reserved4[692];
};

_Static_assert(sizeof(struct i386_boot_args) == 4096, "i386_boot_args must be 4096 bytes");

unsigned char *xnu_fb_va;
u64_t xnu_fb_size;

static struct fki_region kern_pd, physmap_pd, physmap_pdpt, xnu_pml4, xnu_pml5;
/*
 * With 5-level paging every CR3 XNU runs on is a PML5 around one of its PML4s (fki_x86_pml5_fill);
 * xnu_kern_cr3 is the one around xnu_pml4, or xnu_pml4 itself with 4-level paging.
 */
static int xnu_la57;
static u64_t xnu_kern_cr3;
static unsigned long long *kern_pdpt;
static int kern_pdpt_owned;
static int pml4_physmap_owned;
static int fault_reg;
static struct fki_region kmap_pool;
static unsigned int kmap_next;
static u64_t kmap_free_pa;	/* freed page-table pages, linked through their first entry */
static u64_t pdpt_owned_mask[8];

#define XNU_MAX_USER_AS 128
struct xnu_user_as {
	u64_t handle;
	unsigned long long *pml4_va;
	u64_t pml4_pa;
	unsigned long long *pml5_va;	/* 5-level paging only */
	u64_t cr3;			/* what CR3 holds for this address space */
};
static struct xnu_user_as user_as[XNU_MAX_USER_AS];

static unsigned long long *kmap_pt_alloc(u64_t *pa_out);

/* An address space's PML4; *cr3_out gets the value CR3 needs for it. */
static unsigned long long *get_user_pml4(u64_t handle, u64_t *cr3_out, int create)
{
	if (!handle) {
		if (cr3_out)
			*cr3_out = xnu_kern_cr3;
		return xnu_pml4.va;
	}
	for (int i = 0; i < XNU_MAX_USER_AS; i++) {
		if (user_as[i].handle == handle) {
			if (cr3_out)
				*cr3_out = user_as[i].cr3;
			return user_as[i].pml4_va;
		}
	}
	if (!create)
		return 0;
	for (int i = 0; i < XNU_MAX_USER_AS; i++) {
		if (user_as[i].handle == 0) {
			if (!user_as[i].pml4_va) {
				u64_t pa = 0;
				unsigned long long *va = kmap_pt_alloc(&pa);
				if (!va)
					return 0;
				user_as[i].pml4_va = va;
				user_as[i].pml4_pa = pa;
				user_as[i].cr3 = pa;
			}
			if (xnu_la57 && !user_as[i].pml5_va) {
				u64_t pa = 0;
				unsigned long long *va = kmap_pt_alloc(&pa);
				if (!va)
					return 0;
				user_as[i].pml5_va = va;
				user_as[i].cr3 = pa;
			}
			fki_x86_pml4_copy_kernel(user_as[i].pml4_va);
			if (user_as[i].pml5_va)
				fki_x86_pml5_fill(user_as[i].pml5_va, user_as[i].pml4_pa);
			user_as[i].handle = handle;
			if (cr3_out)
				*cr3_out = user_as[i].cr3;
			return user_as[i].pml4_va;
		}
	}
	return 0;
}

void xnu_as_switch_x86_64(u64_t as_handle)
{
	u64_t cr3 = xnu_kern_cr3;
	if (!get_user_pml4(as_handle, &cr3, 1))
		cr3 = xnu_kern_cr3;
	xnu_W.xnu_cr3 = cr3;
}

static unsigned long long *kmap_pt_va(u64_t pa);

/*
 * Give back the page tables under a user page-directory entry: a PDPT (level 3), PD (2) or PT (1) and what it points to.
 * Entries marked PTE_NESTED lead to the shared region's tables, which stay; large pages (bit 7) have none below them.
 * Without this, every process that exits keeps its tables, and a boot with many short-lived processes runs the pool dry.
 */
static void kmap_pt_free_tree(u64_t e, int level)
{
	unsigned long long *t;

	if (!(e & 1ULL) || (e & (1ULL << 9)) || (level < 3 && (e & (1ULL << 7))))
		return;
	t = kmap_pt_va(e & 0x000ffffffffff000ULL);
	if (!t)
		return;
	if (level > 1)
		for (int i = 0; i < 512; i++)
			kmap_pt_free_tree(t[i], level - 1);
	t[0] = kmap_free_pa;
	kmap_free_pa = e & 0x000ffffffffff000ULL;
}

void xnu_as_destroy_x86_64(u64_t as_handle)
{
	if (!as_handle)
		return;
	xnu_last_fault_unmapped = 1;	/* a new process can fault where this one did */
	for (int i = 0; i < XNU_MAX_USER_AS; i++) {
		if (user_as[i].handle == as_handle) {
			if (user_as[i].pml4_va) {
				for (int j = 0; j < 256; j++) {
					kmap_pt_free_tree(user_as[i].pml4_va[j], 3);
					user_as[i].pml4_va[j] = 0;
				}
			}
			if (xnu_W.xnu_cr3 == user_as[i].cr3)
				xnu_W.xnu_cr3 = xnu_kern_cr3;
			user_as[i].handle = 0;
			return;
		}
	}
}

static unsigned long long *kmap_pt_va(u64_t pa);

static unsigned long long *ensure_pdpt(unsigned long long *pml4, unsigned int pml4_idx)
{
	u64_t e = pml4[pml4_idx];
	if (!(e & 1ULL)) {
		u64_t pa = 0;
		unsigned long long *pdpt = kmap_pt_alloc(&pa);
		if (!pdpt)
			return 0;
		pml4[pml4_idx] = pa | 7ULL;
		return pdpt;
	}
	return kmap_pt_va(e & 0x000ffffffffff000ULL);
}

static unsigned long long *ensure_pd(unsigned long long *pdpt, unsigned int pdpt_idx)
{
	u64_t e = pdpt[pdpt_idx];
	if (!(e & 1ULL)) {
		u64_t pa = 0;
		unsigned long long *pd = kmap_pt_alloc(&pa);
		if (!pd)
			return 0;
		pdpt[pdpt_idx] = pa | 7ULL;
		return pd;
	}
	return kmap_pt_va(e & 0x000ffffffffff000ULL);
}

#define PTE_NESTED (1ULL << 9)

int xnu_as_nest_x86_64(u64_t grand_handle, u64_t subord_handle, u64_t va_start, u64_t size)
{
	unsigned long long *grand = get_user_pml4(grand_handle, 0, 1);
	unsigned long long *subord = get_user_pml4(subord_handle, 0, 1);

	if (!grand || !subord)
		return -12;
	u64_t off = 0;
	while (off < size) {
		u64_t v = va_start + off;
		if (v >= 0x0000800000000000ULL)
			break;
		unsigned int pml4_idx = (unsigned int)((v >> 39) & 511);
		unsigned int pdpt_idx = (unsigned int)((v >> 30) & 511);
		unsigned long long *g_pdpt = ensure_pdpt(grand, pml4_idx);
		unsigned long long *s_pdpt = ensure_pdpt(subord, pml4_idx);
		if (!g_pdpt || !s_pdpt)
			return -12;
		if ((v & 0x3fffffffULL) == 0 && (size - off) >= (1ULL << 30)) {
			if (!ensure_pd(s_pdpt, pdpt_idx))
				return -12;
			g_pdpt[pdpt_idx] = (s_pdpt[pdpt_idx] & ~PTE_NESTED) | PTE_NESTED;
			off += (1ULL << 30);
		} else {
			unsigned int pd_idx = (unsigned int)((v >> 21) & 511);
			unsigned long long *g_pd = ensure_pd(g_pdpt, pdpt_idx);
			unsigned long long *s_pd = ensure_pd(s_pdpt, pdpt_idx);
			if (!g_pd || !s_pd)
				return -12;
			if (!(s_pd[pd_idx] & 1ULL)) {
				u64_t pt_pa = 0;
				if (!kmap_pt_alloc(&pt_pa))
					return -12;
				s_pd[pd_idx] = pt_pa | 7ULL;
			}
			g_pd[pd_idx] = (s_pd[pd_idx] & ~PTE_NESTED) | PTE_NESTED;
			off += 0x200000ULL;
		}
	}
	return 0;
}

/*
 * pmap_unnest: XNU clears the grand pmap's directory entries over the range (a nested 1 GiB entry at once), and enters pages
 * afresh in the grand pmap afterwards. Do the same here, or the grand pmap keeps pointing at the shared region's tables.
 */
void xnu_as_unnest_x86_64(u64_t handle, u64_t va, u64_t size)
{
	unsigned long long *pml4 = get_user_pml4(handle, 0, 0);

	if (xnu_last_fault_far - va < size)
		xnu_last_fault_unmapped = 1;
	if (!pml4)
		return;
	for (u64_t off = 0; off < size;) {
		u64_t v = va + off;
		u64_t pdpt_e, pd_e;
		unsigned long long *pdpt, *pd;
		unsigned int pdpt_idx = (unsigned int)((v >> 30) & 511);

		if (v >= 0x0000800000000000ULL)
			break;
		pdpt_e = pml4[(v >> 39) & 511];
		pdpt = (pdpt_e & 1ULL) ? kmap_pt_va(pdpt_e & 0x000ffffffffff000ULL) : 0;
		if (!pdpt) {
			off += 1ULL << 30;
			continue;
		}
		pd_e = pdpt[pdpt_idx];
		if (pd_e & PTE_NESTED) {
			pdpt[pdpt_idx] = 0;
			off += 1ULL << 30;
			continue;
		}
		pd = (pd_e & 1ULL) ? kmap_pt_va(pd_e & 0x000ffffffffff000ULL) : 0;
		if (pd)
			pd[(v >> 21) & 511] = 0;
		off += 0x200000ULL;
	}
}

static unsigned long long *kmap_pt_alloc(u64_t *pa_out)
{
	unsigned int max_pages = (unsigned int)(kmap_pool.size >> 12);
	unsigned int idx;
	unsigned long long *p;

	if (kmap_free_pa) {	/* a page table freed with its address space */
		u64_t pa = kmap_free_pa;

		p = kmap_pt_va(pa);
		kmap_free_pa = p[0];
		*pa_out = pa;
		for (int i = 0; i < 512; i++)
			p[i] = 0;
		return p;
	}
	if (!kmap_pool.va || kmap_next >= max_pages)
		return 0;
	idx = kmap_next++;
	p = (unsigned long long *)((unsigned char *)kmap_pool.va + ((unsigned long)idx << 12));
	*pa_out = kmap_pool.pa + ((u64_t)idx << 12);
	for (int i = 0; i < 512; i++)
		p[i] = 0;
	return p;
}

static unsigned long long *kmap_pt_va(u64_t pa)
{
	if (!kmap_pool.va || pa < kmap_pool.pa || pa >= kmap_pool.pa + kmap_pool.size)
		return 0;
	return (unsigned long long *)((unsigned char *)kmap_pool.va + (pa - kmap_pool.pa));
}

int xnu_kmap_x86_64_as(u64_t as_handle, u64_t va, u64_t pa, u64_t size, unsigned int prot)
{
	u64_t pte_flags = 1ULL; /* P */
	unsigned long long *last_slot = 0;
	u64_t last_pte = 0;

	if (!kern_pdpt)
		return -22;
	if (prot & LINUX64_PROT_WRITE)
		pte_flags |= 2ULL; /* RW */
	if (!(prot & LINUX64_PROT_EXEC))
		pte_flags |= (1ULL << 63); /* NX */

	for (u64_t off = 0; off < size; off += 4096ULL) {
		u64_t v = (va + off) & ~0xfffULL;
		u64_t p = (pa + off) & ~0xfffULL;
		unsigned int pdpt_idx, pd_idx, pt_idx;
		unsigned long long *pd, *pt;
		u64_t pd_e, pt_e;

		if (v < 0x0000800000000000ULL && xnu_pml4.va) {
			unsigned long long *pml4 = get_user_pml4(as_handle, 0, 1);
			if (!pml4)
				return -12;
			unsigned int pml4_idx = (unsigned int)((v >> 39) & 511);
			unsigned long long *pdpt;
			u64_t pdpt_e = pml4[pml4_idx];
			if (p >= xnu_img.region.size)
				return -22;
			if (!(pdpt_e & 1ULL)) {
				u64_t pdpt_pa = 0;
				pdpt = kmap_pt_alloc(&pdpt_pa);
				if (!pdpt)
					return -12;
				pml4[pml4_idx] = pdpt_pa | 7ULL;
			} else {
				pdpt = kmap_pt_va(pdpt_e & 0x000ffffffffff000ULL);
				if (!pdpt)
					return -22;
			}
			pdpt_idx = (unsigned int)((v >> 30) & 511);
			pd_e = pdpt[pdpt_idx];
			if (!(pd_e & 1ULL)) {
				u64_t pd_pa = 0;
				pd = kmap_pt_alloc(&pd_pa);
				if (!pd)
					return -12;
				pdpt[pdpt_idx] = pd_pa | 7ULL;
			} else {
				pd = kmap_pt_va(pd_e & 0x000ffffffffff000ULL);
				if (!pd)
					return -22;
				/*
				 * A nested entry (the shared region) is the other pmap's table, shared as XNU's own tables share it:
				 * write through it. A private copy would go stale when XNU changes the shared entry (pageout, COW),
				 * leaving user mappings of pages XNU has freed and reused.
				 */
			}
			pd_idx = (unsigned int)((v >> 21) & 511);
			pt_e = pd[pd_idx];
			if (!(pt_e & 1ULL)) {
				u64_t pt_pa = 0;
				pt = kmap_pt_alloc(&pt_pa);
				if (!pt)
					return -12;
				pd[pd_idx] = pt_pa | 7ULL;
			} else {
				pt = kmap_pt_va(pt_e & 0x000ffffffffff000ULL);
				if (!pt)
					return -22;
			}
			pt_idx = (unsigned int)((v >> 12) & 511);
			pt[pt_idx] = (xnu_img.region.pa + p) | pte_flags | 4ULL;
			continue;
		}

		if (v < XNU_X86_KERNEL_BASE || v >= XNU_X86_VA_HI)
			continue;
		pdpt_idx = (unsigned int)((v >> 30) & 511);
		if (pdpt_idx == 0) {
			/*
			 * PDPT[0] is 2M-mapped at boot for XNU DRAM [0..boot_map): virtual = KERNEL_BASE + physical, which is how the
			 * kernel image is mapped. XNU's own allocations (kmem, zone pages) start right above the image, in the same
			 * window, and are backed by whatever page the VM hands out: a mapping to any other page than the identity one
			 * has to replace it, or the address stays on the wrong page, one somebody else owns.
			 */
			unsigned long long *kpd = kern_pd.va;
			u64 ident = v - XNU_X86_KERNEL_BASE;

			pd_idx = (unsigned int)((v >> 21) & 511);
			pt_idx = (unsigned int)((v >> 12) & 511);
			pt_e = kpd[pd_idx];
			if (!(pt_e & 1ULL))
				continue;
			if (pt_e & (1ULL << 7)) {		/* still a 2M page */
				u64 pt_pa = 0;

				if (p == ident)
					continue;		/* what is mapped already */
				if (p >= xnu_img.region.size)
					return -22;
				pt = kmap_pt_alloc(&pt_pa);
				if (!pt)
					return -12;
				for (int i = 0; i < 512; i++)
					pt[i] = (xnu_img.region.pa + (((u64)pd_idx << 21) | ((u64)i << 12))) | 3ULL;	/* identity, RWX */
				fki_window_set(&kpd[pd_idx], pt_pa | 3ULL);
			} else {
				pt = kmap_pt_va(pt_e & 0x000ffffffffff000ULL);
				if (!pt)
					return -22;
			}
			last_slot = &pt[pt_idx];
			/* the identity page keeps its RWX; anything else is mapped as XNU asked */
			last_pte = (xnu_img.region.pa + p) | (p == ident ? 3ULL : pte_flags);
			*last_slot = last_pte;
			continue;
		}
		if (pdpt_idx >= 510)
			return -22;
		if (p >= xnu_img.region.size)
			return -22;

		pd_e = kern_pdpt[pdpt_idx];
		if (!(pd_e & 1ULL)) {
			u64_t pd_pa = 0;
			pd = kmap_pt_alloc(&pd_pa);
			if (!pd)
				return -12;
			pdpt_owned_mask[pdpt_idx >> 6] |= (1ULL << (pdpt_idx & 63));
			fki_window_set(&kern_pdpt[pdpt_idx], pd_pa | 3ULL);
		} else {
			pd = kmap_pt_va(pd_e & 0x000ffffffffff000ULL);
			if (!pd)
				return -22;
		}

		pd_idx = (unsigned int)((v >> 21) & 511);
		pt_e = pd[pd_idx];
		if (!(pt_e & 1ULL)) {
			u64_t pt_pa = 0;
			pt = kmap_pt_alloc(&pt_pa);
			if (!pt)
				return -12;
			pd[pd_idx] = pt_pa | 3ULL;
		} else {
			pt = kmap_pt_va(pt_e & 0x000ffffffffff000ULL);
			if (!pt)
				return -22;
		}

		pt_idx = (unsigned int)((v >> 12) & 511);
		last_slot = &pt[pt_idx];
		last_pte = (xnu_img.region.pa + p) | pte_flags;
		*last_slot = last_pte;
	}
	if (last_slot)
		fki_window_set(last_slot, last_pte);
	return 0;
}

int xnu_kmap_x86_64(u64_t va, u64_t pa, u64_t size, unsigned int prot)
{
	return xnu_kmap_x86_64_as(0, va, pa, size, prot);
}

int xnu_kunmap_x86_64_as(u64_t as_handle, u64_t va, u64_t size)
{
	unsigned long long *last_slot = 0;

	if (xnu_last_fault_far - va < size)
		xnu_last_fault_unmapped = 1;
	if (!kern_pdpt)
		return 0;
	for (u64_t off = 0; off < size; off += 4096ULL) {
		u64_t v = (va + off) & ~0xfffULL;
		unsigned int pdpt_idx, pd_idx, pt_idx;
		unsigned long long *pd, *pt;
		u64_t pd_e, pt_e;

		if (v < 0x0000800000000000ULL && xnu_pml4.va) {
			unsigned long long *pml4 = get_user_pml4(as_handle, 0, 0);
			if (!pml4)
				continue;
			unsigned int pml4_idx = (unsigned int)((v >> 39) & 511);
			unsigned long long *pdpt;
			u64_t pdpt_e = pml4[pml4_idx];
			if (!(pdpt_e & 1ULL))
				continue;
			pdpt = kmap_pt_va(pdpt_e & 0x000ffffffffff000ULL);
			if (!pdpt)
				continue;
			pdpt_idx = (unsigned int)((v >> 30) & 511);
			pd_e = pdpt[pdpt_idx];
			if (!(pd_e & 1ULL))
				continue;
			pd = kmap_pt_va(pd_e & 0x000ffffffffff000ULL);
			if (!pd)
				continue;
			pd_idx = (unsigned int)((v >> 21) & 511);
			pt_e = pd[pd_idx];
			if (!(pt_e & 1ULL))
				continue;
			pt = kmap_pt_va(pt_e & 0x000ffffffffff000ULL);
			if (!pt)
				continue;
			pt_idx = (unsigned int)((v >> 12) & 511);
			pt[pt_idx] = 0;
			continue;
		}
		if (v < XNU_X86_KERNEL_BASE || v >= XNU_X86_VA_HI)
			continue;
		pdpt_idx = (unsigned int)((v >> 30) & 511);
		if (pdpt_idx == 0) {
			/* only what was replaced above: the rest of the window is the boot-time identity mapping */
			unsigned long long *kpd = kern_pd.va;

			pt_e = kpd[(v >> 21) & 511];
			if ((pt_e & 1ULL) && !(pt_e & (1ULL << 7))) {
				pt = kmap_pt_va(pt_e & 0x000ffffffffff000ULL);
				if (pt) {
					last_slot = &pt[(v >> 12) & 511];
					*last_slot = 0;
				}
			}
			continue;
		}
		if (pdpt_idx >= 510)
			continue;
		if (!(pdpt_owned_mask[pdpt_idx >> 6] & (1ULL << (pdpt_idx & 63))))
			continue;
		pd_e = kern_pdpt[pdpt_idx];
		if (!(pd_e & 1ULL))
			continue;
		pd = kmap_pt_va(pd_e & 0x000ffffffffff000ULL);
		if (!pd)
			continue;
		pd_idx = (unsigned int)((v >> 21) & 511);
		pt_e = pd[pd_idx];
		if (!(pt_e & 1ULL))
			continue;
		pt = kmap_pt_va(pt_e & 0x000ffffffffff000ULL);
		if (!pt)
			continue;
		pt_idx = (unsigned int)((v >> 12) & 511);
		last_slot = &pt[pt_idx];
		*last_slot = 0;
	}
	if (last_slot)
		fki_window_set(last_slot, 0);
	return 0;
}

int xnu_kunmap_x86_64(u64_t va, u64_t size)
{
	return xnu_kunmap_x86_64_as(0, va, size);
}

void xnu_boot_cleanup_x86_64(void)
{
	if (fault_reg) {
		fki_fault_unregister();
		fault_reg = 0;
	}
	xnu_kfault = 0;
	xnu_kfault_recover = 0;
	if (kern_pdpt) {
		for (unsigned int i = 1; i < 510; i++) {
			if (pdpt_owned_mask[i >> 6] & (1ULL << (i & 63))) {
				fki_window_set(&kern_pdpt[i], 0);
			}
		}
	}
	for (int i = 0; i < 8; i++)
		pdpt_owned_mask[i] = 0;
	if (kern_pdpt_owned && kern_pdpt) {
		fki_window_set(&kern_pdpt[0], 0);
		kern_pdpt_owned = 0;
		kern_pdpt = 0;
	}
	if (kmap_pool.va) {
		fki_contig_free(&kmap_pool);
		kmap_pool.va = 0;
		kmap_next = 0;
		kmap_free_pa = 0;
	}
	if (pml4_physmap_owned) {
		fki_x86_pml4_set(480, 0);
		pml4_physmap_owned = 0;
	}
	if (kern_pd.va) {
		fki_contig_free(&kern_pd);
		kern_pd.va = 0;
	}
	if (physmap_pd.va) {
		fki_contig_free(&physmap_pd);
		physmap_pd.va = 0;
	}
	xnu_W.xnu_cr3 = 0;
	for (int i = 0; i < XNU_MAX_USER_AS; i++) {
		user_as[i].handle = 0;
		user_as[i].pml4_va = 0;
		user_as[i].pml4_pa = 0;
		user_as[i].pml5_va = 0;
		user_as[i].cr3 = 0;
	}
	xnu_kern_cr3 = 0;
	if (xnu_pml5.va) {
		fki_contig_free(&xnu_pml5);
		xnu_pml5.va = 0;
	}
	if (xnu_pml4.va) {
		fki_contig_free(&xnu_pml4);
		xnu_pml4.va = 0;
	}
	if (physmap_pdpt.va) {
		fki_contig_free(&physmap_pdpt);
		physmap_pdpt.va = 0;
	}
	if (xnu_img.region.va) {
		fki_contig_free(&xnu_img.region);
		xnu_img.region.va = 0;
	}
}

int xnu_boot_m2_x86_64(int ram_mb, const char *cmdline_extra)
{
	u64_t image_size = xnu_img.vmhigh - xnu_img.vmlow;
	u64_t image_off;
	u64_t want, boot_map;
	int err;

	if (xnu_img.vmlow < XNU_X86_KERNEL_BASE || xnu_img.vmhigh >= XNU_X86_VA_HI) {
		xnu_logs("xnu: unexpected x86_64 link address");
		return -22;
	}
	image_off = xnu_img.vmlow - XNU_X86_KERNEL_BASE;
	want = image_off + image_size + 0x80000 + ((u64_t)ram_mb << 20);
	err = fki_contig_alloc((unsigned long)want, &xnu_img.region);
	if (err) {
		xnu_logkv("xnu: contiguous allocation failed, err", (u64_t)err);
		return err;
	}
	if (xnu_img.region.pa & 0x1fffffULL) {
		xnu_logs("xnu: contiguous region not 2 MiB aligned");
		return -22;
	}
	xnu_logkv("xnu: contiguous DRAM phys", xnu_img.region.pa);
	xnu_logkv("xnu: contiguous DRAM size", xnu_img.region.size);

	/*
	 * Map up to 1 GiB of DRAM into PML4[511].PDPT[0] (KERNEL_BASE) and PML4[480].PDPT[0] (PHYSMAP). With 5-level
	 * paging these are entries of the PML4 under PML5[511], which holds the same addresses.
	 */
	xnu_la57 = fki_x86_la57();
	boot_map = xnu_img.region.size;
	if (boot_map > (1ULL << 30))
		boot_map = (1ULL << 30);

	if (fki_contig_alloc(4096, &kern_pd) ||
	    fki_contig_alloc(4096, &physmap_pd) ||
	    fki_contig_alloc(4096, &physmap_pdpt) ||
	    fki_contig_alloc(4096, &xnu_pml4) ||
	    fki_contig_alloc(48 * 1024 * 1024, &kmap_pool)) {
		xnu_logs("xnu: failed to allocate bootstrap page tables");
		return -12;
	}
	kmap_next = 0;
	kmap_free_pa = 0;
	for (int i = 0; i < 8; i++)
		pdpt_owned_mask[i] = 0;

	{
		unsigned long long *kpd = kern_pd.va;
		unsigned long long *ppd = physmap_pd.va;
		unsigned long long *ppdpt = physmap_pdpt.va;

		for (u64_t o = 0; o < boot_map; o += 0x200000ULL) {
			u64_t pa = xnu_img.region.pa + o;
			kpd[o >> 21] = pa | (1ULL << 7) | (1ULL << 1) | 1ULL;			/* 2M RWX */
			ppd[o >> 21] = pa | (1ULL << 63) | (1ULL << 7) | (1ULL << 1) | 1ULL;	/* 2M RW NX */
		}
		ppdpt[0] = physmap_pd.pa | (1ULL << 1) | 1ULL;
	}

	err = fki_x86_pml4_set(480, physmap_pdpt.pa | (1ULL << 1) | 1ULL);
	if (err) {
		xnu_logkv("xnu: PML4[480] unavailable, err", (u64_t)err);
		return err;
	}
	pml4_physmap_owned = 1;

	fki_u64 l1pa = 0;
	err = fki_window_l1(XNU_X86_KERNEL_BASE, &kern_pdpt, &l1pa);
	if (err) {
		xnu_logkv("xnu: no PDPT for KERNEL_BASE, err", (u64_t)err);
		return err;
	}
	if (kern_pdpt[0]) {
		xnu_logkv("xnu: PDPT[0] already in use by Linux", kern_pdpt[0]);
		return -16;
	}
	fki_window_set(&kern_pdpt[0], kern_pd.pa | (1ULL << 1) | 1ULL);
	kern_pdpt_owned = 1;
	fki_x86_pml4_copy_kernel(xnu_pml4.va);
	xnu_kern_cr3 = xnu_pml4.pa;
	if (xnu_la57) {
		if (fki_contig_alloc(4096, &xnu_pml5)) {
			xnu_logs("xnu: failed to allocate the PML5");
			return -12;
		}
		fki_x86_pml5_fill(xnu_pml5.va, xnu_pml4.pa);
		xnu_kern_cr3 = xnu_pml5.pa;
	}
	xnu_W.xnu_cr3 = xnu_kern_cr3;
	xnu_logs(xnu_la57 ? "xnu: x86_64 kernel window (PML4[511].PDPT[0]) & physmap (PML4[480]) mapped, 5-level paging"
			  : "xnu: x86_64 kernel window (PML4[511].PDPT[0]) & physmap (PML4[480]) mapped");

	unsigned char *base = (unsigned char *)XNU_X86_KERNEL_BASE;
	err = macho_copy(&xnu_img, base + image_off);
	if (err) {
		xnu_logkv("xnu: macho_copy failed, err", (u64_t)err);
		return err;
	}
	xnu_img.slide = 0;

	/* Place boot_args, EFI MemoryMap, and minimal ADT right after the kernel image */
	u64_t off_ba = (image_off + image_size + 0xfffULL) & ~0xfffULL;
	u64_t off_mm = off_ba + 0x1000ULL;
	u64_t off_dt = off_mm + 0x1000ULL;

	struct i386_boot_args *ba = (struct i386_boot_args *)(base + off_ba);
	struct efi_mem_range *mm = (struct efi_mem_range *)(base + off_mm);
	struct adt a;

	/* Zero-initialize boot_args */
	for (unsigned long i = 0; i < sizeof(*ba); i++)
		((unsigned char *)ba)[i] = 0;

	mm[0].Type = 7; /* kEfiConventionalMemory */
	mm[0].Pad = 0;
	mm[0].PhysicalStart = 0;
	mm[0].VirtualStart = XNU_X86_PHYSMAP_BASE;
	mm[0].NumberOfPages = boot_map >> 12;
	mm[0].Attribute = 0xfULL;

	adt_init(&a, base + off_dt, 0x10000);
	adt_node(&a, 2, 5); /* / */
	adt_prop_str(&a, "name", "device-tree");
	adt_prop_str(&a, "model", "MacPro7,1");
	adt_node(&a, 4, 0); /* /chosen */
	adt_prop_str(&a, "name", "chosen");
	adt_prop_u64(&a, "dram-base", xnu_img.region.pa);
	adt_prop_u64(&a, "dram-size", xnu_img.region.size);
	{
		unsigned char seed[64];
		fki_random(seed, sizeof(seed));
		adt_prop(&a, "random-seed", seed, sizeof(seed));
	}
	adt_node(&a, 1, 1); /* /cpus */
	adt_prop_str(&a, "name", "cpus");
	adt_node(&a, 5, 0); /* /cpus/cpu0 */
	adt_prop_str(&a, "name", "cpu0");
	adt_prop_str(&a, "compatible", "xnulinux,cpu");
	adt_prop_str(&a, "state", "running");
	adt_prop_u32(&a, "reg", 0);
	adt_prop_u64(&a, "timebase-frequency", fki_counter_frequency());
	adt_node(&a, 1, 0); /* /defaults */
	adt_prop_str(&a, "name", "defaults");
	/* IOPlatformExpertDevice puts an in-memory IODTNVRAM on /options when the node exists. Tahoe's kernelmanagerd
	 * stops with "NVRAM isn't supported on this system?" without it, and with no kernelmanagerd the IOKit registry
	 * never goes quiet, so WindowServer waits in IOKitWaitQuiet forever. */
	adt_node(&a, 1, 0); /* /options */
	adt_prop_str(&a, "name", "options");
	adt_node(&a, 1, 1); /* /efi */
	adt_prop_str(&a, "name", "efi");
	adt_node(&a, 4, 0); /* /efi/platform */
	adt_prop_str(&a, "name", "platform");
	{
		/*
		 * The machine's SMBIOS UUID on a Mac. XNU derives IOPlatformUUID from it, which gethostuuid() waits for (and
		 * cfprefsd with it). A fixed one: the same machine on every boot, as ByHost preferences and keychains expect.
		 */
		static const unsigned char system_id[16] = {
			0x78, 0x6e, 0x75, 0x6c, 0x69, 0x6e, 0x75, 0x78, 0x2d, 0x78, 0x38, 0x36, 0x5f, 0x36, 0x34, 0x01
		};
		adt_prop(&a, "system-id", system_id, sizeof(system_id));
	}
	/* tsc_init takes the TSC's rate from these when the hypervisor publishes none (KVM without invariant TSC, as when
	 * nested under Hyper-V): it would otherwise read MSR_FLEX_RATIO and MSR_PLATFORM_INFO, which KVM does not
	 * implement (#GP). The bus is the TSC, as in the boot args' FSBFrequency. */
	adt_prop_u64(&a, "FSBFrequency", fki_counter_frequency());
	adt_prop_u64(&a, "TSCFrequency", fki_counter_frequency());
	if (a.err) {
		xnu_logs("xnu: ADT overflow");
		return -22;
	}

	u64_t off_fb = (off_dt + adt_size(&a) + 0xfffULL) & ~0xfffULL;
	u64_t fb_bytes = 1280ULL * 800ULL * 4ULL;
	if (off_fb + fb_bytes <= boot_map) {
		xnu_fb_va = base + off_fb;
		xnu_fb_size = fb_bytes;
		for (u64_t i = 0; i < fb_bytes; i += 8)
			*(u64_t *)(xnu_fb_va + i) = 0;
		ba->Video.v_baseAddr = off_fb;
		ba->Video.v_display = 1;
		ba->Video.v_rowBytes = 1280U * 4U;
		ba->Video.v_width = 1280U;
		ba->Video.v_height = 800U;
		ba->Video.v_depth = 32U;
		ba->VideoV1.v_baseAddr = (u32_t)off_fb;
		ba->VideoV1.v_display = 1;
		ba->VideoV1.v_rowBytes = 1280U * 4U;
		ba->VideoV1.v_width = 1280U;
		ba->VideoV1.v_height = 800U;
		ba->VideoV1.v_depth = 32U;
	}

	ba->Revision = (xnu_img.filetype == MH_FILESET) ? 1 : 0;
	ba->Version = 2;
	ba->efiMode = 64;
	ba->kaddr = (u32_t)image_off;
	ba->ksize = (u32_t)((off_fb + fb_bytes + 0xfffULL) & ~0xfffULL) - (u32_t)image_off;
	if (xnu_img.filetype == MH_FILESET)
		ba->KC_hdrs_vaddr = image_off;
	ba->MemoryMap = (u32_t)off_mm;
	ba->MemoryMapSize = sizeof(struct efi_mem_range);
	ba->MemoryMapDescriptorSize = sizeof(struct efi_mem_range);
	ba->MemoryMapDescriptorVersion = 1;
	ba->deviceTreeP = (u32_t)off_dt;
	ba->deviceTreeLength = (u32_t)adt_size(&a);
	ba->PhysicalMemorySize = boot_map;
	ba->FSBFrequency = fki_counter_frequency();

	const char *cmd = (cmdline_extra && cmdline_extra[0]) ? cmdline_extra : "-v serial=3 debug=0x8";
	/* -nomt_core keeps XNU off the core PMU (osfmk/x86_64/cpc_x86_64.c), whatever else the boot args say: Linux owns
	 * it (perf, the NMI watchdog), and a guest's PMU need not take what XNU writes there (a KVM guest on Granite Rapids
	 * took a #GP in cpc_machine_regs_reset). */
	static const char pmu_off[] = "-nomt_core ";
	unsigned long n = x_strlen(cmd);
	if (n > sizeof(ba->CommandLine) - sizeof(pmu_off))
		n = sizeof(ba->CommandLine) - sizeof(pmu_off);
	x_memcpy(ba->CommandLine, pmu_off, sizeof(pmu_off) - 1);
	x_memcpy(ba->CommandLine + sizeof(pmu_off) - 1, cmd, n);
	ba->CommandLine[sizeof(pmu_off) - 1 + n] = 0;

	/* Wire LINUX64 symbols */
	u64_t a_vstart = macho_sym(&xnu_img, "_vstart");
	u64_t a_init = a_vstart ? a_vstart : macho_sym(&xnu_img, "_i386_init");
	unsigned long entry_arg = a_vstart ? (unsigned long)off_ba : (unsigned long)ba;
	if (!a_init)
		a_init = xnu_img.entry ? (xnu_img.entry + xnu_img.slide) : 0;

	u64_t a_hook = macho_sym(&xnu_img, "_linux64_hook");
	u64_t a_slide = macho_sym(&xnu_img, "_linux64_slide");
	u64_t a_abi = macho_sym(&xnu_img, "_linux64_abi_version");
	u64_t a_host_abi = macho_sym(&xnu_img, "_linux64_host_abi_version");
	u64_t a_kfr = macho_sym(&xnu_img, "_linux64_kernel_fault_recover");
	u64_t a_kf = macho_sym(&xnu_img, "_linux64_kernel_fault");

	if (!a_init || !a_hook) {
		xnu_logs("xnu: _i386_init/_vstart or _linux64_hook missing");
		return -2;
	}
	if (a_abi && *(unsigned int *)a_abi != LINUX64_ABI_VERSION) {
		xnu_logkv("xnu: LINUX64_ABI_VERSION mismatch", *(unsigned int *)a_abi);
		return -22;
	}
	if (a_host_abi)
		*(unsigned int *)a_host_abi = LINUX64_ABI_VERSION;
	if (a_slide)
		*(u64_t *)a_slide = xnu_img.slide;
	if (a_kfr)
		xnu_kfault_recover = (void *)a_kfr;
	if (a_kf)
		xnu_kfault = (void *)a_kf;
	*(u64_t *)a_hook = (u64_t)xnu_world_upcall;

	if (fki_fault_register(XNU_X86_KERNEL_BASE, XNU_X86_VA_HI, xnu_fault_x86_64) == 0) {
		fault_reg = 1;
		xnu_logs("xnu: x86_64 Shadow IDT fault handler registered");
	}

	xnu_logkv("xnu: entering x86_64 kernel at", a_init);
	xnu_in_xnu = 1;
	long r = xnu_world_call((unsigned long)a_init, entry_arg);
	xnu_in_xnu = 0;
	extern void xnu_fault_report_deferred(void);
	xnu_fault_report_deferred();
	xnu_logkv("xnu: x86_64 kernel world returned", (u64_t)r);
	return 0;
}
