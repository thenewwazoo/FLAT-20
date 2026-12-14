; SPDX-License-Identifier: GPL-3.0-only
; tools/blockcount's self-test (run.py --selftest): a function written by hand whose instruction count is known, and
; whose answer is wrong if the counter disturbs anything it must not: the flags (subs here, b.ne in the next block),
; x16 / x17 (live across block heads), and a leaf's red zone (stored below sp, read back in the next block).
;
;   uint64_t bc_t1(uint64_t n)   runs 5 + 10 n + floor(n / 2) instructions (n > 0); returns n (n + 1) / 2 + 7 n +
;                                5 floor(n / 2)
	.section	__TEXT,__text,regular,pure_instructions
	.globl	_bc_t1
	.p2align	2
_bc_t1:
	mov	x1, #0                          ; entry: 3
	mov	x3, #0
	cbz	x0, Ldone
Lloop:                                  ; a branch target: 4
	add	x1, x1, x0
	mov	x16, #7                         ; x16 live into the next block
	mov	x17, #5                         ; x17 live two blocks on
	subs	x0, x0, #1                      ; NZCV set here, read by b.ne three block heads on
LBB900_1:                               ; a head (by its name): 4
	add	x1, x1, x16
	str	x1, [sp, #-16]                  ; the red zone (a leaf may use 128 bytes below sp) ...
	mov	x1, #0
	tbz	x0, #0, LBB900_2                ; (rewritten around a b when counted: that b is not counted)
	add	x3, x3, x17                     ; after a conditional branch: 1 (x0 odd)
LBB900_2:                               ; 2
	ldr	x1, [sp, #-16]                  ; ... read back here
	b.ne	Lloop
Ldone:                                  ; 2
	add	x0, x1, x3
	ret
