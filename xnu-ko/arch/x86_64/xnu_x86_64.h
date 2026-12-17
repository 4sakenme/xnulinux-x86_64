// SPDX-License-Identifier: APSL-2.0
/* Shared internal declarations for xnu.ko x86_64 backend. */
#pragma once
#include "../../../fki-ko/fki.h"
#include "../../macho.h"

#define XNU_X86_PHYSMAP_BASE	0xfffff00000000000ULL	/* PML4[480], below KERNEL_BASE */
#define XNU_X86_KERNEL_BASE	0xffffff8000000000ULL	/* PML4[511].PDPT[0] */
#define XNU_X86_VA_HI		0xffffffff80000000ULL	/* Linux kernel text starts here */

extern struct xnu_image xnu_img;
extern unsigned char *xnu_fb_va;
extern u64_t xnu_fb_size;
extern volatile int xnu_in_xnu;
extern unsigned long (*xnu_kfault_recover)(unsigned long pc, unsigned long far, unsigned long esr);
extern int (*xnu_kfault)(unsigned long far, unsigned long err);
extern unsigned long xnu_last_fault_far;
extern int xnu_last_fault_unmapped;
extern void xnu_fault_tramp(void);

void xnu_logs(const char *s);
void xnu_logkv(const char *k, u64_t v);

int xnu_fault_x86_64(unsigned long far, unsigned long esr, void *regs);
int xnu_boot_m2_x86_64(int ram_mb, const char *cmdline_extra);
void xnu_boot_cleanup_x86_64(void);
int xnu_kmap_x86_64(u64_t va, u64_t pa, u64_t size, unsigned int prot);
int xnu_kunmap_x86_64(u64_t va, u64_t size);
int xnu_kmap_x86_64_as(u64_t as_handle, u64_t va, u64_t pa, u64_t size, unsigned int prot);
int xnu_kunmap_x86_64_as(u64_t as_handle, u64_t va, u64_t size);
void xnu_as_switch_x86_64(u64_t as_handle);
void xnu_as_destroy_x86_64(u64_t as_handle);
int xnu_as_nest_x86_64(u64_t grand_handle, u64_t subord_handle, u64_t va_start, u64_t size);
void xnu_as_unnest_x86_64(u64_t handle, u64_t va, u64_t size);
