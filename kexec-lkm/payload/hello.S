/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * P2 test payload for kexec-lkm: a bare arm64 "Image" that proves the jump
 * landed.  Entered with MMU/caches off, x0 = DTB.  It writes a Linux pstore
 * console record (persistent_ram_buffer) into warsaw's ramoops region, then
 * spins until the watchdog kexec_lkm armed bites (the only reset that keeps DDR).  After Android boots again the text shows up in
 * /sys/fs/pstore/console-ramoops-0 (if DDR survives the warm reset).
 */
#define RAMOOPS_BASE	0xa3500000	/* /reserved-memory/ramoops-region, console zone first */
#define PRZ_SIG		0x43474244	/* "DBGC" */
#define IMEM_CRUMB	0x14680780	/* kexec_lkm_uapi.h: KEXEC_LKM_IMEM_BASE + KEXEC_LKM_CRUMB_OFF */
#define CRUMB_MAGIC	0x4d4c584b	/* "KXLM" */
#define PSCI_SYSTEM_RESET 0x84000009
#define PSCI_SYSTEM_RESET2 0xc4000012	/* PSCI 1.1; type 0 = SYSTEM_WARM_RESET */
/* Gunyah watchdog, SMCCC fast SMC32 vendor-hypervisor calls (as Linux gunyah_wdt.c) */
#define GH_WDT_CONTROL	0x86000005	/* x1: bit1 reserved-set, bit0 enable */
#define GH_WDT_SET_TIME	0x86000008	/* x1: bark ms, x2: bite ms */

	.section .text
	.globl _head
_head:
	b	start				/* code0 */
	.long	0				/* code1 */
	.quad	0				/* text_offset */
	.quad	_end - _head			/* image_size */
	.quad	0xa				/* flags: LE, 4K pages, place anywhere */
	.quad	0, 0, 0
	.ascii	"ARM\x64"
	.long	0

start:
	mov	x19, x0				/* dtb */

	/* IMEM breadcrumb first: on-chip SRAM survives the reset, DDR does not. */
	ldr	x1, =IMEM_CRUMB
	mrs	x2, CurrentEL
	str	x2, [x1, #8]			/* arg0 = CurrentEL */
	str	x19, [x1, #16]			/* arg1 = dtb */
	adr	x2, _head
	str	x2, [x1, #24]			/* seq  = load address */
	mov	w2, #100			/* step 100 = payload landed */
	str	w2, [x1, #4]
	ldr	w2, =CRUMB_MAGIC
	str	w2, [x1]
	dsb	sy

	ldr	x20, =RAMOOPS_BASE + 12		/* data[] */
	mov	x21, #0				/* length */

	adr	x1, msg_hello
	bl	puts
	mrs	x0, CurrentEL
	bl	puthex
	adr	x1, msg_mpidr
	bl	puts
	mrs	x0, mpidr_el1
	bl	puthex
	adr	x1, msg_dtb
	bl	puts
	mov	x0, x19
	bl	puthex
	adr	x1, msg_magic
	bl	puts
	ldr	w0, [x19]			/* fdt magic, big endian d00dfeed */
	bl	puthex
	adr	x1, msg_pc
	bl	puts
	adr	x0, _head
	bl	puthex
	adr	x1, msg_end
	bl	puts

	/* header: sig, start (write offset), size (valid bytes) */
	ldr	x1, =RAMOOPS_BASE
	ldr	w2, =PRZ_SIG
	str	w2, [x1]
	str	w21, [x1, #4]
	str	w21, [x1, #8]
	dsb	sy

	/*
	 * kexec_lkm armed the Gunyah watchdog before jumping; only its bite keeps
	 * DDR on warsaw.  Spin and never reset ourselves, so a "reboot" boot
	 * reason can only come from the old kernel's shutdown path.
	 */
#ifdef RESET_AFTER
	/* E2: reset ourselves; with the PMIC reason preset the phone lands in fastboot. */
	ldr	x0, =PSCI_SYSTEM_RESET
	smc	#0
#endif
1:	wfi
	b	1b

/* append NUL-terminated string at x1 */
puts:
	ldrb	w2, [x1], #1
	cbz	w2, 2f
	strb	w2, [x20, x21]
	add	x21, x21, #1
	b	puts
2:	ret

/* append x0 as 0x%016x */
puthex:
	mov	w2, #'0'
	strb	w2, [x20, x21]
	add	x21, x21, #1
	mov	w2, #'x'
	strb	w2, [x20, x21]
	add	x21, x21, #1
	mov	x3, #60
3:	lsr	x2, x0, x3
	and	x2, x2, #0xf
	cmp	x2, #10
	add	x4, x2, #'0'
	add	x5, x2, #('a' - 10)
	csel	x2, x4, x5, lo
	strb	w2, [x20, x21]
	add	x21, x21, #1
	subs	x3, x3, #4
	b.ge	3b
	ret

msg_hello:	.asciz "\n[kexec-lkm hello payload] landed. CurrentEL="
msg_mpidr:	.asciz " MPIDR="
msg_dtb:	.asciz " dtb="
msg_magic:	.asciz " fdt[0]="
msg_pc:		.asciz " load="
msg_end:	.asciz "\nspinning until the Gunyah watchdog bites\n"
	.ltorg
	.balign 4096
_end:
