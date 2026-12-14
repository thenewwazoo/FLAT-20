/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (C) 2026 Leo Kuroshita (@kurogedelic), Hügelton Instruments */
/* IRQ entry wrappers: save what a C call may clobber, call the C body,
 * restore, csync, rti. clang does not emit the csync needed before rti,
 * so ISRs are not written in C directly. */
	.macro FM1_ISR name, body
	.section .text.\name,"ax",@progbits
	.globl \name
\name:
	[--sp] = {psr, rets, reti}
	[--sp] = {r3-r0}
	call \body
	{r3-r0} = [sp++]
	{psr, rets, reti} = [sp++]
	csync
	rti
	.endm

/* the same, for a body in RAM (FM1_HOT, .ram_code): out of a direct call's reach from XIP, so through a register
 * (r0, saved above) */
	.macro FM1_ISR_FAR name, body
	.section .text.\name,"ax",@progbits
	.globl \name
\name:
	[--sp] = {psr, rets, reti}
	[--sp] = {r3-r0}
	r0 = \body
	call r0
	{r3-r0} = [sp++]
	{psr, rets, reti} = [sp++]
	csync
	rti
	.endm

	FM1_ISR isr_timer5, fm1_timer5_irq
#if FM1_RAMCODE
	FM1_ISR_FAR isr_alnk0, fm1_alnk0_irq		/* the audio interrupt's body runs from RAM (hal/fm1_cc.h) */
#else
	FM1_ISR isr_alnk0, fm1_alnk0_irq
#endif
