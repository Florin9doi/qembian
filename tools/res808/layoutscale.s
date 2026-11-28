@ EXPERIMENT (docs/research/808-resolution-experiments.md, experiments 3-4): scale every decoded Avkon scalable
@ layout line by NUM/2^SHIFT at run time (assembled by tools/res808/gen.py: NUM 2 or 3, SHIFT 0 or 1; default
@ 3/2). Placed at 0x80310000 (free ROM gap, nokia-808-res15 only); the two
@ MirrorValues helpers of AknLayout2scalable.dll (808 fw 113.010.1508: window 0x81780de6, text 0x817812b2,
@ called last by every WindowLine/TextLine/WindowTable/TextTable/Get*ComponentById export) are replaced by
@ "movs r1,#isText; ldr r2,=scale+1; bx r2" (a tail call: scale returns to their caller; mirroring for
@ right-to-left languages is dropped in this experiment).
@ r0 = TAknWindowComponentLayoutImp* / TAknTextComponentLayoutImp*, r1 = 1 for a text line.
@ Cells l,t,r,b,W,H (TInt16 at +0x0e..+0x18): ELayoutEmpty (-16380) kept; parent-relative values
@ (8192 < v <= 16384 = ELayoutP) keep P and scale the offset; other values v -> (3v)>>1 (arithmetic).
@ Text lines: an encoded font id (bit 31) at +0x1c gets its pixel height (bits 21..30) scaled the same way.
	.syntax unified
	.ifndef NUM
	.set NUM, 3
	.endif
	.ifndef SHIFT
	.set SHIFT, 1
	.endif
@ rd = (rs * NUM) >> SHIFT, with rt as scratch; shift arithmetic (signed) or logical (unsigned)
	.macro mulnum rd, rs, rt, sh
	adds	\rt, \rs, \rs
	.if NUM == 3
	adds	\rd, \rt, \rs
	.else
	movs	\rd, \rt
	.endif
	.if SHIFT
	\sh	\rd, \rd, #SHIFT
	.endif
	.endm
	.thumb
	.text
	.global scale
	.thumb_func
scale:
	push	{r4-r7, lr}
	movs	r2, r0
	adds	r2, #14
	movs	r3, #6
	movs	r6, #1
	lsls	r6, r6, #14		@ r6 = ELayoutP = 0x4000
1:	ldrh	r4, [r2]
	lsls	r4, r4, #16
	asrs	r4, r4, #16		@ v (signed)
	adds	r5, r4, r6
	cmp	r5, #4			@ v == -16380 (ELayoutEmpty)?
	beq	4f
	subs	r5, r6, r4		@ d = P - v
	lsrs	r7, r5, #13		@ 0 <= d < 8192: parent-relative
	bne	2f
	mulnum	r7, r5, r7, lsrs	@ d * factor
	subs	r4, r6, r7		@ P - d * factor
	b	3f
2:	mulnum	r4, r4, r7, asrs	@ v * factor
3:	strh	r4, [r2]
4:	adds	r2, #2
	subs	r3, #1
	bne	1b
	cmp	r1, #0
	beq	9f
	ldr	r4, [r0, #0x1c]		@ iFont
	cmp	r4, #0
	bge	9f			@ not an encoded font id
	lsls	r5, r4, #1
	lsrs	r5, r5, #22		@ h = bits 21..30
	mulnum	r7, r5, r7, lsrs	@ h * factor
	subs	r7, r7, r5
	lsls	r7, r7, #21
	adds	r4, r4, r7
	str	r4, [r0, #0x1c]
9:	pop	{r4-r7, pc}
