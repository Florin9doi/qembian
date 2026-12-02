@ H-808-res-qml (docs/research/808-resolution-experiments.md "QML at native density"): Qt Quick views laid out at
@ the 808's 360x640 and drawn xK (K = NUM/2^SHIFT, NUM 3) through a QGraphicsView transform, as Qt 5's
@ devicePixelRatio would. Placed in the free ROM gap after the layout scaler; reached from patched copies of
@ QtDeclarative.dll and symbianplugin_1_1_3.dll (ROFS, RAM-loaded: their trampolines load this absolute address,
@ which needs no relocation). Firmware 113.010.1508 offsets come in as --defsym from tools/res808/gen.py:
@   RET_OFF     return address (Thumb bit set) of QDeclarativeView::resizeEvent's call of
@               QGraphicsView::resizeEvent, as an offset from QtDeclarative's code base
@   IAT_RESIZE  QtDeclarative code offset of the import word for QGraphicsView::resizeEvent
@   STUB_CTOR   QtDeclarative code offset of the import stub QTransform::QTransform()
@   STUB_SCALE  QtDeclarative code offset of the import stub QTransform::scale(float, float)
@   DELTA       QtGui: QGraphicsView::setTransform(QTransform const&, bool) - QGraphicsView::resizeEvent
@   OFF_MODE, OFF_ROOT  QDeclarativeViewPrivate::resizeMode, ::declarativeItemRoot
@   SH_RET      return address (Thumb bit set) of QDeclarativeView::sizeHint's call of rootObjectSize
@   ROOTSIZE    QDeclarativeViewPrivate::rootObjectSize (code offset, Thumb bit set)
@   SR_RET      the same for QDeclarativeView::setRootObject's call (d->initialSize)
@   W1_RET, W2_RET  returns of updateSize's two width() calls
@   FK          K as IEEE float bits (qreal is float in this Qt)
@   I2D         __aeabi_i2d in dfpaeabi.dll (XIP ROM)
@   I2F         __aeabi_i2f in dfpaeabi.dll; STUB_SCENERECT QtDeclarative's import stub QGraphicsView::setSceneRect
@   FMUL        __aeabi_fmul in dfpaeabi.dll (XIP ROM)
@   SHAPE_RET   inputlib.dll: return (Thumb bit set) of export 597's call that appends a scene rect to the window
@               shape list; SHAPE_APPEND that callee (Thumb bit set), both code offsets
	.syntax unified
	.thumb
	.text
	.p2align 2

@ ---- QtDeclarative: r2 = 0 (QWidget::width), 1 (QWidget::height), 2 (end of QDeclarativeView::resizeEvent),
@ 3 (QDeclarativeViewPrivate::rootObjectSize for sizeHint / setRootObject). Every process, the virtual keyboard's
@ peninputserver included (its window shape: "shape" below).
	.globl qml
	.thumb_func
qml:
	cmp	r2, #2
	beq	resize
	cmp	r2, #3
	beq	sizehint
	@ the view's width()/height() for QDeclarativeViewPrivate::updateSize (its only caller, in the branch that sizes
	@ a QDeclarativeItem root to a SizeRootObjectToView view): data->crect / K, so the root gets the 808's logical
	@ size; the width query also sets the view's transform (a view whose resize events all came before its root,
	@ as smartshare's, gets it here)
	cmp	r2, #0
	bne	5f
	push	{r0, r4, r5, lr}
	mov	r4, lr
	ldr	r3, =W1_RET
	subs	r4, r4, r3		@ QtDeclarative code base (page-aligned) for the first width() call,
	lsls	r3, r4, #20
	beq	6f
	mov	r4, lr			@ else the second
	ldr	r3, =W2_RET
	subs	r4, r4, r3
6:	bl	settf
	ldr	r0, [sp, #0]
	bl	setscene
	pop	{r0, r4, r5}
	pop	{r3}
	mov	lr, r3
	movs	r2, #0
5:	ldr	r0, [r0, #0x10]		@ QWidget::data (QWidgetData*)
	lsls	r2, r2, #2
	adds	r0, r0, r2
	ldr	r1, [r0, #0x10]		@ crect.x1 / y1
	ldr	r0, [r0, #0x18]		@ crect.x2 / y2
	subs	r0, r0, r1
	adds	r0, #1
	b	div

@ r0 = QDeclarativeView*, r1 = QResizeEvent*, lr = the return into QDeclarativeView::resizeEvent. A view that sizes
@ its QML root item to itself gets transform scale(K, K) (its scene rect is the root's logical size); then the
@ original tail call QGraphicsView::resizeEvent(this, event).
resize:
	push	{r0, r1, r4, r5, r6, r7, lr}
	sub	sp, #0x34		@ a QTransform (44 bytes); 28 + 52 keeps sp 8-aligned
	mov	r4, lr
	ldr	r3, =RET_OFF
	subs	r4, r4, r3		@ QtDeclarative code base
	ldr	r5, [r0, #4]		@ d
	ldr	r3, =OFF_MODE
	ldr	r6, [r5, r3]
	cmp	r6, #1			@ QDeclarativeView::SizeRootObjectToView
	bne	8f
	ldr	r3, =OFF_ROOT
	ldr	r6, [r5, r3]
	cmp	r6, #0			@ a QDeclarativeItem root (a QGraphicsWidget root is sized by size(): left alone)
	beq	8f
	ldr	r0, [sp, #0x34]		@ this
	bl	settf
8:	ldr	r3, =IAT_RESIZE
	ldr	r3, [r4, r3]
	mov	ip, r3
	add	sp, #0x34
	pop	{r0, r1, r4, r5, r6, r7}
	pop	{r2}
	mov	lr, r2
	bx	ip			@ QGraphicsView::resizeEvent(this, event)

@ r0 = a QDeclarativeView, r4 = QtDeclarative's code base: view->setTransform(QTransform().scale(K, K), false)
@ (a no-op when unchanged); keeps r4-r7
	.thumb_func
settf:
	push	{r4, r5, r6, lr}
	sub	sp, #0x30		@ a QTransform (44 bytes); 16 + 48 keeps sp 8-aligned
	mov	r6, r0
	mov	r0, sp
	ldr	r3, =STUB_CTOR
	adds	r3, r3, r4
	blx	r3			@ QTransform::QTransform()
	mov	r0, sp
	ldr	r1, =FK
	movs	r2, r1
	ldr	r3, =STUB_SCALE
	adds	r3, r3, r4
	blx	r3			@ QTransform::scale(K, K)
	mov	r0, r6
	mov	r1, sp
	movs	r2, #0
	ldr	r3, =IAT_RESIZE
	ldr	r3, [r4, r3]
	ldr	r5, =DELTA
	adds	r3, r3, r5
	blx	r3			@ QGraphicsView::setTransform(t, false)
	add	sp, #0x30
	pop	{r4, r5, r6, pc}

@ r0 = a QDeclarativeView, r4 = QtDeclarative's code base: setSceneRect(QRectF(0, 0, width / K, height / K)), what
@ resizeEvent sets for a root sized to the view (the scene rect left from resize events before the root existed is
@ the native view rect: through the transform the view showed the middle of a 3x larger scene, black)
	.thumb_func
setscene:
	push	{r4, r5, r6, r7, lr}
	sub	sp, #28			@ a QRectF (4 floats); 20 + 28 keeps sp 8-aligned
	mov	r6, r0
	movs	r7, #0
1:	ldr	r0, [r6, #0x10]		@ QWidget::data
	lsls	r1, r7, #2
	adds	r0, r0, r1
	ldr	r1, [r0, #0x10]
	ldr	r0, [r0, #0x18]
	subs	r0, r0, r1
	adds	r0, #1
	bl	div
	ldr	r3, =I2F
	blx	r3			@ __aeabi_i2f
	lsls	r1, r7, #2
	add	r1, sp
	str	r0, [r1, #8]
	adds	r7, #1
	cmp	r7, #2
	bne	1b
	movs	r0, #0
	str	r0, [sp, #0]
	str	r0, [sp, #4]
	mov	r0, r6
	mov	r1, sp
	ldr	r3, =STUB_SCENERECT
	adds	r3, r3, r4
	blx	r3			@ QGraphicsView::setSceneRect(QRectF const&)
	add	sp, #28
	pop	{r4, r5, r6, r7, pc}

@ QDeclarativeViewPrivate::rootObjectSize(QSize *out, d) as called by QDeclarativeView::sizeHint (x K for a
@ transformed view) and by setRootObject (d->initialSize, which it resizes the view to unless equal: the view's own
@ size for a transformed view; with the root's logical width smartshare's view shrank to 360 px and its root to 120).
@ r0 = out, r1 = d, lr = the return.
sizehint:
	push	{r0, r1, r2, r4, r5, r6, r7, lr}	@ 32 bytes: sp stays 8-aligned
	movs	r5, #0			@ r5 = 1: called from setRootObject
	mov	r4, lr
	ldr	r3, =SH_RET
	subs	r4, r4, r3		@ QtDeclarative code base (page-aligned) if called from sizeHint,
	lsls	r3, r4, #20
	beq	1f
	mov	r4, lr			@ else from setRootObject (its d->initialSize, which it resizes the view to)
	ldr	r3, =SR_RET
	subs	r4, r4, r3
	movs	r5, #1
1:	ldr	r3, =ROOTSIZE
	adds	r3, r3, r4
	blx	r3			@ rootObjectSize(out, d)
	ldr	r1, [sp, #4]		@ d
	ldr	r3, =OFF_MODE
	ldr	r2, [r1, r3]
	cmp	r2, #1
	bne	9f
	ldr	r3, =OFF_ROOT
	ldr	r2, [r1, r3]
	cmp	r2, #0
	beq	9f
	ldr	r0, [sp, #0]
	cmp	r5, #0
	bne	2f
	ldr	r1, [r0, #0]		@ sizeHint: the root's size x K
	bl	mulk
	str	r1, [r0, #0]
	ldr	r1, [r0, #4]
	bl	mulk
	str	r1, [r0, #4]
	b	9f
2:	ldr	r1, [sp, #4]		@ setRootObject: the view's own size (d->q->data->crect), so it is not resized
	ldr	r1, [r1, #4]		@ to the root: the root's own numbers mix logical and native px (smartshare:
	ldr	r1, [r1, #0x10]		@ width screen.width = 360, height a native 1842 from its C++)
	ldr	r2, [r1, #0x18]
	ldr	r3, [r1, #0x10]
	subs	r2, r2, r3
	adds	r2, #1
	str	r2, [r0, #0]
	ldr	r2, [r1, #0x1c]
	ldr	r3, [r1, #0x14]
	subs	r2, r2, r3
	adds	r2, #1
	str	r2, [r0, #4]
9:	pop	{r0, r1, r2, r4, r5, r6, r7, pc}

@ r1 = r1 * K (NUM 3: r1 + 2 r1, then >> SHIFT); clobbers r2
	.thumb_func
mulk:
	lsls	r2, r1, #1
	adds	r1, r1, r2
	.if SHIFT
	asrs	r1, r1, #SHIFT
	.endif
	bx	lr

@ ---- symbianplugin_1_1_3.dll (Qt Quick Components): the screen object's TPixelsTwipsAndRotation copy, at the end
@ of the function that reads CWsScreenDevice::GetScreenModeSizeAndRotation. r0 = destination, r1 = the local copy;
@ the pixel size / K (twips kept, so the dpi is the 808's too): components pick the 808's own style parameters.
@ Finishes that function: add sp, #0x18; pop {r4, r5, r6, pc}.
	.globl screen
	.thumb_func
screen:
	movs	r2, r1
	movs	r3, r0
	ldr	r0, [r2, #0]
	bl	div
	str	r0, [r3, #0]
	ldr	r0, [r2, #4]
	bl	div
	str	r0, [r3, #4]
	ldr	r0, [r2, #8]
	str	r0, [r3, #8]
	ldr	r0, [r2, #12]
	str	r0, [r3, #12]
	ldr	r0, [r2, #16]
	str	r0, [r3, #16]
	add	sp, #0x18
	pop	{r4, r5, r6, pc}

@ ---- symbianplugin_1_1_3.dll: two heights it takes from Avkon layouts (scaled by H-808-res-layoutscale) before
@ __aeabi_i2d; r0 = the height, lr = the caller's return
	.globl hdiv
	.thumb_func
hdiv:
	mov	r3, lr
	bl	div
	mov	lr, r3
	ldr	r1, =I2D
	bx	r1

@ ---- xn3layoutengine.dll (H-808-res-hsdots): CXnBackgroundManager's size-change handler (+0x2a584) places the
@ home screen's page dots (one skin image stretched by AknsDrawUtils::DrawFrame) in a rect of hard-coded px: x =
@ width / 2 - 70, y = the toolbar top (bottom - its Avkon layout height, already x K) - 15, size 140 x 15. Its
@ sequence at +0x2a61a calls here (bl to a trampoline in unused export 140) and continues at +0x2a62c: the same
@ rect x K, stored where it stored it. r0 = width / 2, r1 = the rect's bottom, r5 = the toolbar height; the
@ caller's sp + 0x10 / + 0x14 = the TPoint, + 0x4c / + 0x50 = the TSize. Clobbers r2, r3 (dead there).
	.globl xndots
	.thumb_func
xndots:
	push	{r4, lr}		@ the caller's sp = sp + 8
	ldr	r2, =(70 * NUM) >> SHIFT
	subs	r0, r0, r2
	str	r0, [sp, #8 + 0x10]
	subs	r1, r1, r5
	ldr	r2, =(15 * NUM) >> SHIFT
	subs	r1, r1, r2
	str	r1, [sp, #8 + 0x14]
	ldr	r3, =(140 * NUM) >> SHIFT
	str	r3, [sp, #8 + 0x4c]
	str	r2, [sp, #8 + 0x50]
	pop	{r4, pc}

@ ---- inputlib.dll: the window shape of a QML input view (export 597; the virtual keyboard's window in
@ peninputserver): it appends every visible item's sceneBoundingRect to a list that becomes the RRegion for
@ RWindowBase::SetShape. Under the transform above scene coordinates are logical: a view of ours (the same test as
@ resize) gets each rect x K, else the window is cut to a 1/K slice where the keyboard is not drawn.
@ r0 = the list, r1 = the QRectF (qreal float: x, y, w, h), r5 = the caller's object (first word: the view),
@ lr = the return into export 597; ends in the original call (list, rect).
	.globl shape
	.thumb_func
shape:
	push	{r0, r1, r2, r4, r5, r6, r7, lr}	@ 32 bytes: sp stays 8-aligned
	ldr	r3, [r5, #0]		@ the view
	cmp	r3, #0
	beq	9f
	ldr	r3, [r3, #4]		@ d
	ldr	r2, =OFF_MODE
	ldr	r2, [r3, r2]
	cmp	r2, #1			@ SizeRootObjectToView
	bne	9f
	ldr	r2, =OFF_ROOT
	ldr	r2, [r3, r2]
	cmp	r2, #0			@ a QDeclarativeItem root
	beq	9f
	movs	r4, r1
	movs	r6, #0
1:	ldr	r0, [r4, r6]
	ldr	r1, =FK
	ldr	r3, =FMUL
	blx	r3			@ __aeabi_fmul(v, K)
	str	r0, [r4, r6]
	adds	r6, #4
	cmp	r6, #16
	bne	1b
9:	pop	{r0, r1, r2, r4, r5, r6, r7}
	pop	{r3}
	mov	lr, r3
	ldr	r2, =SHAPE_RET
	subs	r3, r3, r2		@ inputlib's code base
	ldr	r2, =SHAPE_APPEND
	adds	r3, r3, r2
	bx	r3			@ the list append (list, rect)

@ r0 = r0 / K for 0 <= r0 < 65536 >> SHIFT (r0 * 2^SHIFT / 3); clobbers r1 only
	.thumb_func
div:
	.if SHIFT
	lsls	r0, r0, #SHIFT
	.endif
	ldr	r1, =0xaaab
	muls	r0, r1, r0
	lsrs	r0, r0, #17
	bx	lr

	.ltorg
