// SPDX-License-Identifier: APSL-2.0
/* World switch between Linux and hosted XNU on x86_64 (see world.S for layout). */
#pragma once
#include "../../../fki-ko/fki.h"

struct xnu_world {
	unsigned long long linux_regs[6];	/* 0: rbx, rbp, r12, r13, r14, r15 */
	unsigned long long linux_rsp;		/* 48 */
	unsigned long long linux_cookie;	/* 56: irq flags from fki_enter */
	unsigned long long linux_cr3;		/* 64 */
	unsigned long long xnu_cr3;		/* 72 */
	unsigned long long linux_gs_base;	/* 80 */
	unsigned long long xnu_gs_base;		/* 88 */
	unsigned long long linux_fs_base;	/* 96 */
	unsigned long long xnu_fs_base;		/* 104 */
	unsigned long long linux_lstar;		/* 112 */
	unsigned long long xnu_lstar;		/* 120 */
	unsigned long long xnu_regs[6];		/* 128: rbx, rbp, r12, r13, r14, r15 */
	unsigned long long xnu_rsp;		/* 176 */
	unsigned long long xnu_xcr0;		/* 184: XNU's XCR0 while an upcall runs Linux code (0: none swapped) */
};

_Static_assert(__builtin_offsetof(struct xnu_world, linux_rsp) == 48, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, linux_cookie) == 56, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, linux_cr3) == 64, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, xnu_cr3) == 72, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, linux_gs_base) == 80, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, xnu_gs_base) == 88, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, xnu_regs) == 128, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, xnu_rsp) == 176, "xnu_world layout");
_Static_assert(__builtin_offsetof(struct xnu_world, xnu_xcr0) == 184, "xnu_world layout");

extern struct xnu_world xnu_W;
extern struct xnu_world *xnu_worlds[];

long xnu_world_call(unsigned long fn, unsigned long arg);
void xnu_world_upcall(unsigned long call, unsigned long a1, unsigned long a2);
void xnu_world_fault_abort(void);
long xnu_hook(unsigned long stage, unsigned long a1, unsigned long a2);
