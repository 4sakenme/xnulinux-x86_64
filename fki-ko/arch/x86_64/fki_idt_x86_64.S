/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shadow IDT stubs for x86_64 (vectors 0..31, including #NMI=2 and #DF=8).
 *
 * When XNU runs in Ring 0, MSR_GS_BASE holds XNU's per-CPU pointer instead of
 * Linux's. Any synchronous or asynchronous exception (0..31) arriving while
 * Shadow IDT is active MUST restore Linux's MSR_GS_BASE via wrmsr (NEVER
 * swapgs in Ring 0) and reload Linux's original IDT before Linux code runs.
 */

#include <linux/linkage.h>
#include <asm/nospec-branch.h>
#include <asm/segment.h>

#define MSR_GS_BASE 0xc0000101
#define FKI_MAX_CPUS_MASK 0x1ff

	.text
	.extern fki_x86_linux_gs
	.extern fki_x86_xnu_gs
	.extern fki_x86_orig_idtr
	.extern fki_x86_shadow_idtr
	.extern fki_x86_shadow_idtr_cpu
	.extern fki_x86_orig_handlers
	.extern fki_x86_fault_cb
	.extern fki_x86_exc_dispatch
	.extern fki_x86_user_frame_ptr
	.extern fki_x86_user_kstack
	.extern fki_x86_user_scratch

/*
 * Common tail-forward to Linux's original IDT handler.
 * Entry stack: [rsp+32]=slot, [rsp+24]=rax, [rsp+16]=rcx, [rsp+8]=rdx, [rsp]=rdi
 * Clobbers nothing after restoring rax/rcx/rdx/rdi; %rax holds vector on entry.
 */
.Lforward_to_linux:
	leaq	fki_x86_orig_handlers(%rip), %rdx
	movq	(%rdx,%rax,8), %rdx
	movq	%rdx, 32(%rsp)
	popq	%rdi
	popq	%rdx
	popq	%rcx
	popq	%rax
	ret

/*
 * Macro for each exception vector 0..31.
 * has_err: 1 if hardware pushed an error code, 0 otherwise.
 * can_forward_xnu: 1 if eligible for fki_x86_fault_cb (#DE=0,#BP=3,#UD=6,#GP=13,#PF=14).
 */
.macro FKI_VEC vec, has_err, can_forward_xnu
	.globl	fki_idt_vec_\vec
	.type	fki_idt_vec_\vec, @function
	.align	16
fki_idt_vec_\vec:
	endbr64
	pushq	$0			/* [rsp+32]: slot for Linux handler ret target */
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	pushq	%rdi

	/* Save live XNU MSR_GS_BASE before restoring Linux's via wrmsr (never swapgs in Ring 0). */
	movl	$MSR_GS_BASE, %ecx
	rdmsr
	shlq	$32, %rdx
	orq	%rax, %rdx
	movq	%rdx, %rdi
	movl	$__CPUNODE_SEG, %ecx	/* ecx = this CPU: the limit of Linux's CPUNODE segment (vgetcpu's LSL; */
	lsl	%ecx, %ecx		/* no RDTSCP, which CPUs before Nehalem lack, and no %gs) */
	andl	$FKI_MAX_CPUS_MASK, %ecx
	leaq	fki_x86_xnu_gs(%rip), %rdx
	movq	%rdi, (%rdx,%rcx,8)
	leaq	fki_x86_linux_gs(%rip), %rdx
	movq	(%rdx,%rcx,8), %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_GS_BASE, %ecx
	wrmsr

	/* Restore Linux's original IDT. */
	lidt	fki_x86_orig_idtr(%rip)

.if \can_forward_xnu
	cmpq	$0, fki_x86_fault_cb(%rip)
	je	1f
	/* Save remaining caller/callee GPRs for fki_x86_exc_dispatch */
	pushq	%rsi
	pushq	%rbp
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	movl	$\vec, %edi
	movl	$\has_err, %esi
	leaq	48(%rsp), %rdx		/* points to [rdi,rdx,rcx,rax,slot,hw_frame...] */
	call	fki_x86_exc_dispatch
	testl	%eax, %eax
	jnz	2f
	/* Handled by XNU: restore XNU MSR_GS_BASE & this CPU's Shadow IDT, then iretq. */
	movl	$__CPUNODE_SEG, %ecx
	lsl	%ecx, %ecx
	andl	$FKI_MAX_CPUS_MASK, %ecx
	movl	%ecx, %esi		/* rsi is restored below */
	leaq	fki_x86_xnu_gs(%rip), %rdx
	movq	(%rdx,%rcx,8), %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_GS_BASE, %ecx
	wrmsr
	shlq	$4, %rsi
	leaq	fki_x86_shadow_idtr_cpu(%rip), %rdx
	lidt	6(%rdx,%rsi)		/* fki_x86_shadow_idtr_cpu[cpu].d: limit 0x1000 + cpu, as XNU's IDTs */
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rbp
	popq	%rsi
	popq	%rdi
	popq	%rdx
	popq	%rcx
	popq	%rax
.if \has_err
	addq	$16, %rsp		/* drop slot + hw error code */
.else
	addq	$8, %rsp		/* drop slot */
.endif
	iretq
2:
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rbp
	popq	%rsi
1:
.endif
	movl	$\vec, %eax
	jmp	.Lforward_to_linux
	.size	fki_idt_vec_\vec, . - fki_idt_vec_\vec
.endm

FKI_VEC 0,  0, 1	/* #DE */
FKI_VEC 1,  0, 0	/* #DB */
FKI_VEC 2,  0, 0	/* NMI */
FKI_VEC 3,  0, 1	/* #BP */
FKI_VEC 4,  0, 0	/* #OF */
FKI_VEC 5,  0, 0	/* #BR */
FKI_VEC 6,  0, 1	/* #UD */
FKI_VEC 7,  0, 0	/* #NM */
FKI_VEC 8,  1, 0	/* #DF (error code) */
FKI_VEC 9,  0, 0
FKI_VEC 10, 1, 0	/* #TS (error code) */
FKI_VEC 11, 1, 0	/* #NP (error code) */
FKI_VEC 12, 1, 0	/* #SS (error code) */
FKI_VEC 13, 1, 1	/* #GP (error code) */
FKI_VEC 14, 1, 1	/* #PF (error code) */
FKI_VEC 15, 0, 0
FKI_VEC 16, 0, 0	/* #MF */
FKI_VEC 17, 1, 0	/* #AC (error code) */
FKI_VEC 18, 0, 0	/* #MC */
FKI_VEC 19, 0, 0	/* #XM */
FKI_VEC 20, 0, 0	/* #VE */
FKI_VEC 21, 1, 1	/* #CP (error code) */
FKI_VEC 22, 0, 0
FKI_VEC 23, 0, 0
FKI_VEC 24, 0, 0
FKI_VEC 25, 0, 0
FKI_VEC 26, 0, 0
FKI_VEC 27, 0, 0
FKI_VEC 28, 0, 0
FKI_VEC 29, 1, 0	/* #VC (error code) */
FKI_VEC 30, 1, 0	/* #SX (error code) */
FKI_VEC 31, 0, 0

	.section .rodata
	.globl	fki_idt_vec_table
	.align	8
fki_idt_vec_table:
	.quad fki_idt_vec_0,  fki_idt_vec_1,  fki_idt_vec_2,  fki_idt_vec_3
	.quad fki_idt_vec_4,  fki_idt_vec_5,  fki_idt_vec_6,  fki_idt_vec_7
	.quad fki_idt_vec_8,  fki_idt_vec_9,  fki_idt_vec_10, fki_idt_vec_11
	.quad fki_idt_vec_12, fki_idt_vec_13, fki_idt_vec_14, fki_idt_vec_15
	.quad fki_idt_vec_16, fki_idt_vec_17, fki_idt_vec_18, fki_idt_vec_19
	.quad fki_idt_vec_20, fki_idt_vec_21, fki_idt_vec_22, fki_idt_vec_23
	.quad fki_idt_vec_24, fki_idt_vec_25, fki_idt_vec_26, fki_idt_vec_27
	.quad fki_idt_vec_28, fki_idt_vec_29, fki_idt_vec_30, fki_idt_vec_31

	.text
	.globl	fki_x86_user_enter_asm
	.type	fki_x86_user_enter_asm, @function
fki_x86_user_enter_asm:
	endbr64
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, fki_x86_user_kstack(%rip)

	/* Build iretq frame: SS=0x2b (__USER_DS), RSP, RFLAGS, CS=0x33 (__USER_CS), RIP */
	pushq	$0x2b
	pushq	56(%rdi)		/* u->rsp */
	movq	136(%rdi), %rax		/* u->rflags */
	andq	$~0x3200, %rax
	orq	$0x2, %rax
	pushq	%rax
	pushq	$0x33
	pushq	128(%rdi)		/* u->rip */

	movq	0(%rdi), %rax
	movq	8(%rdi), %rbx
	movq	16(%rdi), %rcx
	movq	24(%rdi), %rdx
	movq	32(%rdi), %rsi
	movq	48(%rdi), %rbp
	movq	64(%rdi), %r8
	movq	72(%rdi), %r9
	movq	80(%rdi), %r10
	movq	88(%rdi), %r11
	movq	96(%rdi), %r12
	movq	104(%rdi), %r13
	movq	112(%rdi), %r14
	movq	120(%rdi), %r15
	movq	40(%rdi), %rdi
	iretq
	.size	fki_x86_user_enter_asm, . - fki_x86_user_enter_asm

	.globl	fki_x86_syscall_entry
	.type	fki_x86_syscall_entry, @function
fki_x86_syscall_entry:
	movq	%rsp, fki_x86_user_scratch(%rip)
	movq	fki_x86_user_kstack(%rip), %rsp
	pushq	%rax
	movq	fki_x86_user_frame_ptr(%rip), %rax
	movq	%rbx, 8(%rax)
	movq	%rcx, 128(%rax)		/* user RIP */
	movq	%rdx, 24(%rax)
	movq	%rsi, 32(%rax)
	movq	%rdi, 40(%rax)
	movq	%rbp, 48(%rax)
	movq	%r8, 64(%rax)
	movq	%r9, 72(%rax)
	movq	%r10, 80(%rax)
	movq	%r11, 136(%rax)		/* user RFLAGS */
	movq	%r12, 96(%rax)
	movq	%r13, 104(%rax)
	movq	%r14, 112(%rax)
	movq	%r15, 120(%rax)
	popq	%rbx
	movq	%rbx, 0(%rax)		/* user RAX */
	movq	fki_x86_user_scratch(%rip), %rbx
	movq	%rbx, 56(%rax)		/* user RSP */
	movl	$1, 144(%rax)		/* exit_reason = 1 (SYSCALL) */
	jmp	fki_x86_user_exit_asm
	.size	fki_x86_syscall_entry, . - fki_x86_syscall_entry

	.globl	fki_x86_user_exit_fault_asm
	.type	fki_x86_user_exit_fault_asm, @function
fki_x86_user_exit_fault_asm:
	endbr64
	movq	fki_x86_user_frame_ptr(%rip), %rax
	movq	%rbx, 8(%rax)
	movq	%rsi, 32(%rax)
	movq	%rbp, 48(%rax)
	movq	%r8, 64(%rax)
	movq	%r9, 72(%rax)
	movq	%r10, 80(%rax)
	movq	%r11, 88(%rax)
	movq	%r12, 96(%rax)
	movq	%r13, 104(%rax)
	movq	%r14, 112(%rax)
	movq	%r15, 120(%rax)
	.globl	fki_x86_user_exit_asm
fki_x86_user_exit_asm:
	movq	fki_x86_user_kstack(%rip), %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	xorl	%eax, %eax
	ret
	.size	fki_x86_user_exit_fault_asm, . - fki_x86_user_exit_fault_asm

/*
 * fki_run_on_stack(fn, arg, top): fn(arg) on the stack below top (the CPU's alternate stack, when Linux has to run
 * while the current stack is XNU's), then back on the caller's stack. It lives in this file because objtool cannot
 * follow the stack switch and skips the file; its indirect call is CALL_NOSPEC because objtool refuses a bare
 * `call *%rax` in a MITIGATION_RETPOLINE kernel (Ubuntu's, for one), which would also bypass the kernel's mitigation.
 * It returns with a plain ret, as the rest of the file does: RET's jump to __x86_return_thunk is patched only where
 * objtool lists it, and an unpatched one warns ("Unpatched return thunk in use") on the alternate stack.
 */
	.globl	fki_run_on_stack
	.type	fki_run_on_stack, @function
fki_run_on_stack:
	endbr64
	pushq	%rbp
	movq	%rsp, %rbp
	movq	%rsp, %r10
	movq	%rdx, %rsp
	andq	$-16, %rsp
	subq	$8, %rsp
	pushq	%r10
	movq	%rdi, %rax
	movq	%rsi, %rdi
	CALL_NOSPEC rax
	popq	%rsp
	popq	%rbp
	ret
	.size	fki_run_on_stack, . - fki_run_on_stack
