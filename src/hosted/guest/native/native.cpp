// The native engine (guest/guest.h) of the 32-bit ARM hosted build: the phone's user code runs directly on the host CPU
// as AArch32 EL0 code on the thread's user stack; the kernel runs on the host thread's own stack (the supervisor
// stack), entered through the exec trampolines (nkern/linux/arm/vectors_cpu.cpp), the exception path and diversions
// (nkern/linux/arm/ncthrd_cpu.cpp). hosted-arm64 P2. Original work for qembian.
#define __INCLUDE_NTHREADBASE_DEFINES__
#include <nk_priv.h>

static_assert(_FOFF(xg_context, r) == 0 && _FOFF(xg_context, cpsr) == 64 && _FOFF(xg_context, d) == 72 &&
              _FOFF(xg_context, tpidrurw) == 328 && sizeof(xg_context) == 360, "xg_context layout (HostedNativeJump)");

// load every register of the context and continue at its pc (ARM or Thumb): the target address goes into the word
// below the user sp, then sp, lr, r0-r12, and `ldr pc` from that word (interworking). The flags are set before the
// loads, which do not change them.
extern "C" void HostedNativeJump(const xg_context* aCtx) __attribute__((noreturn));
__asm__(
	".text\n .arm\n .balign 4\n .global HostedNativeJump\n HostedNativeJump:\n"
	"	ldr	r1, [r0, #60]\n"			// pc
	"	ldr	r2, [r0, #64]\n"			// cpsr
	"	tst	r2, #0x20\n"
	"	orrne	r1, r1, #1\n"			// Thumb
	"	ldr	r3, [r0, #52]\n"			// sp
	"	str	r1, [r3, #-4]\n"
	"	ldr	r1, [r0, #328]\n"			// TPIDRURW
	"	mcr	p15, 0, r1, c13, c0, 2\n"
	"	msr	apsr_nzcvqg, r2\n"
	"	mov	ip, r0\n"
	"	ldr	sp, [ip, #52]\n"
	"	ldr	lr, [ip, #56]\n"
	"	ldm	ip, {r0-r12}\n"
	"	ldr	pc, [sp, #-4]\n");

TUint32 HostedNativeEnters;

__attribute__((noreturn)) static void NativeEnter(xg_context* aCtx)
	{
	SLxThread* lx = LxSelf();
	// from here on, kernel entries of this thread run below this frame: nothing above it is used again
	lx->iSvcTop = ((TUint32)__builtin_frame_address(0) - 64) & ~7u;
	aCtx->flags |= XG_CTX_LIVE;
	++HostedNativeEnters;
	HostedNativeJump(aCtx);
	}

// the user registers of a thread that is not running: interrupted in user code (parked in its suspend handler, its
// signal context outside its host stack), or blocked in the kernel after an exec (the trampoline saved them:
// XG_CTX_SAVED); -1 for a thread that never ran user code
static int32_t NativeGetContext(void* aNThread, xg_context* aOut)
	{
	NThread* t = (NThread*)aNThread;
	SLxThread* lx = t->iLx;
	if (!lx)
		return -1;
	if (!lx->iCtx || LxOnHostStack(lx, lx->iCtx->mc.sp))
		{
		if (!(t->iGuest.flags & XG_CTX_SAVED))
			return -1;
		*aOut = t->iGuest;
		aOut->flags &= ~XG_CTX_LIVE;
		return 0;
		}
	const hsigcontext& c = lx->iCtx->mc;
	*aOut = t->iGuest;
	for (TInt i = 0; i < 11; ++i)
		aOut->r[i] = c.r[i];
	aOut->r[11] = c.fp;
	aOut->r[12] = c.ip;
	aOut->r[13] = c.sp;
	aOut->r[14] = c.lr;
	aOut->r[15] = c.pc;
	aOut->cpsr = (c.cpsr & (XG_CPSR_WRITABLE | XG_CPSR_T)) | XG_CPSR_USER;
	aOut->flags &= ~XG_CTX_LIVE;
	return 0;
	}

static int32_t NativeSetContext(void*, const xg_context*)
	{
	return -1;			// [doubt] P2: needed by debuggers only
	}

static void Flush(uint32_t aBase, uint32_t aSize)
	{
	hsys(SYS_ARM_cacheflush, aBase, aBase + aSize, 0);
	}

static void Nothing(uint32_t, uint32_t)
	{
	}

extern "C" const xg_engine xg_native_engine = { "native", NativeEnter, NativeGetContext, NativeSetContext, Flush, Flush, Nothing };
extern "C" const xg_engine* xg_the_engine = &xg_native_engine;
