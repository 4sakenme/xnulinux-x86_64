/* SPDX-License-Identifier: APSL-2.0 */
/*
 * World switch between Linux x86_64 and hosted XNU x86_64.
 * Layout matches struct xnu_world in world.h.
 */

/*
 * Locate this CPU's xnu_world pointer by CPU number: the limit of Linux's CPUNODE segment (selector 0x7b, checked
 * by fki.ko), as vgetcpu reads it. Unlike RDTSCP, LSL is on every x86-64 CPU, and it needs no %gs.
 * Clobbers rcx. Result in reg.
 */
.macro GET_WORLD reg
	movl	$0x7b, %ecx
	lsl	%ecx, %ecx
	andl	$0xff, %ecx
	leaq	xnu_worlds(%rip), \reg
	movq	(\reg,%rcx,8), \reg
	testq	\reg, \reg
	jnz	9f
	leaq	xnu_W(%rip), \reg
9:
.endm

	.text
	.extern xnu_worlds
	.extern xnu_W
	.extern fki_enter
	.extern fki_leave
	.extern fki_x86_cr3_read
	.extern fki_x86_cr3_write
	.extern fki_x86_gs_read
	.extern fki_x86_gs_write
	.extern fki_x86_xcr0_to_linux
	.extern fki_x86_xcr0_write
	.extern xnu_hook

	.globl	xnu_world_call
	.type	xnu_world_call, @function
xnu_world_call:
	endbr64
	/* Save fn (%rdi), arg (%rsi) across GET_WORLD */
	movq	%rdi, %r10
	movq	%rsi, %r11
	GET_WORLD %r9
	movq	%rbx, 0(%r9)
	movq	%rbp, 8(%r9)
	movq	%r12, 16(%r9)
	movq	%r13, 24(%r9)
	movq	%r14, 32(%r9)
	movq	%r15, 40(%r9)
	movq	%rsp, 48(%r9)

	movq	%r10, %r12		/* r12 = fn */
	movq	%r11, %r13		/* r13 = arg */
	movq	%r9,  %r14		/* r14 = w */

	xorl	%edi, %edi
	xorl	%esi, %esi
	call	fki_enter
	movq	%rax, 56(%r14)		/* linux_cookie */

	call	fki_x86_gs_read
	movq	%rax, 80(%r14)		/* linux_gs_base */

	movq	72(%r14), %rdi		/* xnu_cr3 */
	testq	%rdi, %rdi
	jz	1f
	call	fki_x86_cr3_read
	movq	%rax, 64(%r14)		/* linux_cr3 */
	movq	72(%r14), %rdi
	call	fki_x86_cr3_write
1:
	movq	88(%r14), %rdi		/* xnu_gs_base */
	testq	%rdi, %rdi
	jz	2f
	call	fki_x86_gs_write
2:
	movq	%r13, %rdi		/* arg */
	call	*%r12			/* fn(arg) */

	/* Normal return from fn */
	xorl	%r15d, %r15d
	jmp	.Lleave_xnu

	.globl	xnu_world_fault_abort
	.type	xnu_world_fault_abort, @function
xnu_world_fault_abort:
	endbr64
	GET_WORLD %r14
xnu_world_abort:
	movl	$1, %r15d
.Lleave_xnu:
	movq	80(%r14), %rdi		/* linux_gs_base */
	testq	%rdi, %rdi
	jz	30f
	call	fki_x86_gs_write
30:
	movq	72(%r14), %rax		/* xnu_cr3 */
	testq	%rax, %rax
	jz	3f
	movq	64(%r14), %rdi		/* linux_cr3 */
	call	fki_x86_cr3_write
3:
	movq	48(%r14), %rsp		/* restore linux_rsp */
	movq	56(%r14), %rdi		/* linux_cookie */
	xorl	%esi, %esi
	call	fki_leave

	movq	%r15, %rax		/* return 0 (normal) or 1 (abort) */
	movq	0(%r14),  %rbx
	movq	8(%r14),  %rbp
	movq	16(%r14), %r12
	movq	24(%r14), %r13
	movq	40(%r14), %r15
	movq	32(%r14), %r14
	ret
	.size	xnu_world_call, . - xnu_world_call
	.size	xnu_world_fault_abort, . - xnu_world_fault_abort

	.globl	xnu_world_upcall
	.type	xnu_world_upcall, @function
xnu_world_upcall:
	endbr64
	movq	%rdi, %r10
	movq	%rsi, %r11
	movq	%rdx, %r8
	GET_WORLD %r9
	movq	%rbx, 128(%r9)
	movq	%rbp, 136(%r9)
	movq	%r12, 144(%r9)
	movq	%r13, 152(%r9)
	movq	%r14, 160(%r9)
	movq	%r15, 168(%r9)
	movq	%rsp, 176(%r9)

	movq	%r10, %r12		/* call */
	movq	%r11, %r13		/* a1 */
	movq	%r8,  %r14		/* a2 */
	movq	%r9,  %r15		/* w */

	/* Save XNU GS_BASE, then restore Linux GS_BASE and CR3 before calling xnu_hook */
	call	fki_x86_gs_read
	movq	%rax, 88(%r15)		/* xnu_gs_base */
	movq	80(%r15), %rdi
	call	fki_x86_gs_write
	movq	72(%r15), %rax
	testq	%rax, %rax
	jz	4f
	movq	64(%r15), %rdi
	call	fki_x86_cr3_write
4:
	/* Linux's XCR0 for xnu_hook (XNU's may lack what Linux code uses, e.g. AVX-512) */
	call	fki_x86_xcr0_to_linux
	movq	%rax, 184(%r15)		/* xnu_xcr0 */
	movq	%r12, %rdi
	movq	%r13, %rsi
	movq	%r14, %rdx
	call	xnu_hook
	testq	%rax, %rax
	jz	5f
	movq	%r15, %r14
	jmp	xnu_world_abort
5:
	movq	%rax, %r12		/* preserve hook return (0) across cr3/gs writes */
	movq	184(%r15), %rdi		/* XNU's XCR0 back */
	call	fki_x86_xcr0_write
	/* Restore XNU CR3 and GS_BASE */
	movq	72(%r15), %rdi
	testq	%rdi, %rdi
	jz	6f
	call	fki_x86_cr3_write
6:
	movq	88(%r15), %rdi
	testq	%rdi, %rdi
	jz	7f
	call	fki_x86_gs_write
7:
	movq	%r12, %rax
	movq	176(%r15), %rsp
	movq	128(%r15), %rbx
	movq	136(%r15), %rbp
	movq	144(%r15), %r12
	movq	152(%r15), %r13
	movq	160(%r15), %r14
	movq	168(%r15), %r15
	ret
	.size	xnu_world_upcall, . - xnu_world_upcall

/*
 * Deferred kernel #PF trampoline: runs in XNU world with XNU's MSR_GS_BASE
 * after Shadow IDT returns from exc_dispatch. Preserves all GPRs + RFLAGS.
 */
	.globl	xnu_fault_tramp
	.type	xnu_fault_tramp, @function
xnu_fault_tramp:
	endbr64
	subq	$8, %rsp		/* slot for target RIP */
	pushfq
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, %rbp
	movq	%rbp, %rdi		/* the frame: how xnu_fault_deferred finds this thread's fault */
	andq	$-16, %rsp
	call	xnu_fault_deferred
	movq	%rbp, %rsp
	movq	%rax, 128(%rsp)
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rax
	popfq
	retq
	.size	xnu_fault_tramp, . - xnu_fault_tramp
