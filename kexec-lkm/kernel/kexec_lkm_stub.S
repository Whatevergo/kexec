/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Final hop into the next kernel.  This code is copied to its own page and
 * entered at its physical address through a temporary identity map held in
 * TTBR0_EL1, with all exceptions masked and every other CPU already off.
 *
 *   x0 = physical entry point of the next image
 *   x1 = physical address of its DTB
 *
 * It must stay position independent and touch no memory.
 */
#include <linux/linkage.h>
#include <asm/assembler.h>
#include <asm/sysreg.h>

	.section .rodata, "a"
	.balign 64
	.globl kexec_lkm_stub_start
	.globl kexec_lkm_stub_end
kexec_lkm_stub_start:
	mov	x19, x0
	mov	x20, x1

	/* As arch/arm64/kernel/cpu-reset.S: drop to MMU off, caches off. */
	mov_q	x12, INIT_SCTLR_EL1_MMU_OFF
	isb				/* pre_disable_mmu_workaround (A53 819472) */
	msr	sctlr_el1, x12
	isb

	ic	iallu
	dsb	nsh
	isb

	/* arm64 boot protocol: x0 = dtb, x1..x3 = 0 */
	mov	x0, x20
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x19
kexec_lkm_stub_end:
