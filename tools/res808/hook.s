@ replacement for a MirrorValues helper: r1 = isText, tail call to scale at 0x80310000 (Thumb)
	.syntax unified
	.thumb
	.text
	movs	r1, #ISTEXT
	ldr	r2, 1f
	bx	r2
	nop
1:	.word	0x80310001
