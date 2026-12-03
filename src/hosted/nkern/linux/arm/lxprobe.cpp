// Hosted EKA2, Linux platform, 32-bit ARM: code probes, ARM11 instruction emulation, the fault report's registers.
// Moved unchanged from lxhost.cpp (hosted-arm64 P1 CPU split). Original work for qembian; no Symbian code.
#define __INCLUDE_NTHREADBASE_DEFINES__
#include <nk_priv.h>

// ---- code probes: an undefined instruction at an address in loaded code; the first hit prints the
// thread, pc and lr, puts the original instruction back and continues (a one-shot breakpoint without a
// debugger). Thumb (bit 0 of the address set): 16-bit UDF 0xde00; ARM: 0xe7f000f0.
struct SProbe { TUint32 iAddr; TUint32 iOrig; TBool iThumb; TInt iCondReg; TUint32 iCondVal; TInt iLogged;
                TUint32 iCaptureNth, iHits; };
static SProbe Probes[256];
static TInt ProbeCount;
TInt HostedProbeHits;

TInt HostedAddProbe(TUint32 aAddr);
// a conditional probe: logs only when register aReg (0..12) equals aValue (up to 4 times) and stays armed;
// the probed instruction must be a Thumb PUSH (a function entry), which the handler emulates
TInt HostedAddProbeIf(TUint32 aAddr, TInt aReg, TUint32 aValue)
	{
	TInt r = HostedAddProbe(aAddr);
	if (r == KErrNone)
		{
		SProbe& p = Probes[ProbeCount - 1];
		if (!p.iThumb || (p.iOrig & 0xfe00) != 0xb400)
			return KErrNotSupported;		// left as a one-shot probe
		p.iCondReg = aReg;
		p.iCondVal = aValue;
		}
	return r;
	}

TInt HostedAddProbe(TUint32 aAddr)
	{
	if (ProbeCount == 256)
		return KErrOverflow;
	TBool thumb = aAddr & 1;
	TUint32 a = aAddr & ~1u;
	TUint32 page = a & ~0xfffu;
	hsys(SYS_mprotect, page, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC);
	SProbe& p = Probes[ProbeCount++];
	p.iAddr = a;
	p.iThumb = thumb;
	p.iCondReg = -1;
	p.iLogged = 0;
	p.iCaptureNth = 0;
	p.iHits = 0;
	if (thumb)
		{
		p.iOrig = *(volatile TUint16*)a;
		*(volatile TUint16*)a = 0xdeee;		// a Thumb UDF Linux reports as SIGILL (0xde01 is its breakpoint: SIGTRAP)
		}
	else
		{
		p.iOrig = *(volatile TUint32*)a;
		*(volatile TUint32*)a = 0xe7f000f0;
		}
	return KErrNone;
	}

static uint32_t& Reg(hsigcontext& c, TInt n);

// ---- block capture (hosted-arm64 P2, plan 8.2): the inputs of the Nth execution of a guest block, for replay on the PC
// (tools/xlat/capture.py): its code bytes, r0-r15 and cpsr, VFP d0-d31 and FPSCR, and every readable user page a register
// points into (with the guest's rights from the memory model), as /out/capture-<addr>-<n>.xgc. The results are not
// captured: the replay computes them by running the block natively (an AArch32 helper) and through the translator's IR.
// Firmware bytes: the files stay under build/ (htest's vmout), never in the repository.
//   htest --env CAPTURE=addr[:nth]        a ROM address (bit 0: Thumb); hits before the nth emulate the block's first
//                                         instruction, which must then be a push (Thumb push / ARM stmdb sp!)
extern "C" uint32_t xg_k_query_page(uint32_t aAddr) __attribute__((weak));	// the memory model (kn_* tests)

struct SCaptureHeader
	{
	char iMagic[8];				// "XGCAP1"
	TUint32 iVersion, iAddr, iThumb, iNth;
	TUint32 iR[16], iCpsr, iFpscr, iHasVfp, iNPages;
	TUint32 iCodeAddr, iCodeSize, iPad[2];
	TUint64 iD[32];
	};

// the compat VFP record in the signal frame's uc_regspace (arm64 Linux, COMPAT_VFP_MAGIC): d0-d31, fpscr
static TBool ReadVfp(hucontext* aUc, TUint64* aD, TUint32& aFpscr)
	{
	const TUint32* rs = (const TUint32*)(((TUint32)(aUc + 1) + 7) & ~7u);
	if (rs[0] != 0x56465001u)
		return EFalse;
	memcpy(aD, rs + 2, 32 * 8);
	aFpscr = rs[2 + 64];
	return ETrue;
	}

TUint32 HostedCaptures;		// tests

static void CaptureWrite(hucontext* aUc, const SProbe& aP)
	{
	static SCaptureHeader h;		// in a signal handler: no big stack frame; one capture at a time (probes are rare)
	memclr(&h, sizeof h);
	memcpy(h.iMagic, "XGCAP1", 6);
	h.iVersion = 1;
	h.iAddr = aP.iAddr;
	h.iThumb = aP.iThumb;
	h.iNth = aP.iHits;
	hsigcontext& c = aUc->mc;
	for (TInt i = 0; i < 11; ++i)
		h.iR[i] = c.r[i];
	h.iR[11] = c.fp; h.iR[12] = c.ip; h.iR[13] = c.sp; h.iR[14] = c.lr; h.iR[15] = aP.iAddr;
	h.iCpsr = c.cpsr;
	h.iHasVfp = ReadVfp(aUc, h.iD, h.iFpscr);
	h.iCodeAddr = aP.iAddr & ~3u;
	h.iCodeSize = 512;
	// the pages: what the registers point at, the stack around sp, the code (literal pools)
	static TUint32 pages[48];
	TInt n = 0;
	TUint32 cand[16 + 4];
	TInt nc = 0;
	for (TInt i = 0; i < 15; ++i)
		cand[nc++] = h.iR[i];
	cand[nc++] = h.iR[13] - 0x1000;
	cand[nc++] = h.iR[13] + 0x1000;
	cand[nc++] = h.iCodeAddr;
	cand[nc++] = h.iCodeAddr + h.iCodeSize;
	for (TInt i = 0; i < nc && n < 48; ++i)
		{
		TUint32 pg = cand[i] & ~0xfffu;
		TBool dup = EFalse;
		for (TInt k = 0; k < n; ++k)
			dup |= pages[k] == pg;
		TUint32 rights = xg_k_query_page ? xg_k_query_page(pg) : 0;
		if (!dup && (rights & XG_PAGE_READ))
			pages[n++] = pg;
		}
	h.iNPages = n;
	char path[64];
	hsnprintf(path, sizeof path, "/out/capture-%08x-%u.xgc", aP.iAddr | (aP.iThumb ? 1 : 0), aP.iHits);
	TInt fd = hsys(SYS_openat, -100, path, 0x241 /* O_WRONLY | O_CREAT | O_TRUNC */, 0644);
	if (fd < 0)
		{
		hprintf("CAPTURE %08x: cannot write %s (%d)\n", aP.iAddr, path, fd);
		return;
		}
	hwrite(fd, &h, sizeof h);
	static TUint8 page[4096];
	for (TInt k = 0; k < n; ++k)
		{
		TUint32 hdr[2] = { pages[k], xg_k_query_page(pages[k]) };
		memcpy(page, (const TAny*)pages[k], 4096);
		if (aP.iAddr - pages[k] < 4096)		// the original instruction, not the probe's UDF
			{
			if (aP.iThumb)
				*(TUint16*)(page + (aP.iAddr - pages[k])) = (TUint16)aP.iOrig;
			else
				*(TUint32*)(page + (aP.iAddr - pages[k])) = aP.iOrig;
			}
		hwrite(fd, hdr, sizeof hdr);
		hwrite(fd, page, 4096);
		}
	hsys(SYS_close, fd);
	++HostedCaptures;
	hprintf("CAPTURE %08x%s hit %u: %d pages%s -> %s\n", aP.iAddr, aP.iThumb ? " (Thumb)" : "", aP.iHits, n,
	        h.iHasVfp ? ", VFP" : "", path);
	}

// emulate the push the probe replaced (Thumb push {..[, lr]} / ARM stmdb sp!, {..}); EFalse if it is not one
static TBool EmulatePush(const SProbe& aP, hucontext* aUc)
	{
	hsigcontext& c = aUc->mc;
	TUint32 list, n = 0;
	if (aP.iThumb && (aP.iOrig & 0xfe00) == 0xb400)
		list = (aP.iOrig & 0xff) | ((aP.iOrig & 0x100) ? 1u << 14 : 0);
	else if (!aP.iThumb && (aP.iOrig & 0xffff0000u) == 0xe92d0000u)
		list = aP.iOrig & 0xffff;
	else
		return EFalse;
	n = __builtin_popcount(list);
	TUint32* sp = (TUint32*)(c.sp - 4 * n);
	TInt k = 0;
	for (TInt r = 0; r < 16; ++r)
		if (list & (1u << r))
			sp[k++] = Reg(c, r);
	c.sp = (TUint32)sp;
	c.pc += aP.iThumb ? 2 : 4;
	return ETrue;
	}

TInt HostedAddCapture(TUint32 aAddr, TUint32 aNth)
	{
	TInt r = HostedAddProbe(aAddr);
	if (r != KErrNone)
		return r;
	SProbe& p = Probes[ProbeCount - 1];
	p.iCaptureNth = aNth ? aNth : 1;
	if (p.iCaptureNth > 1 && !(p.iThumb ? (p.iOrig & 0xfe00) == 0xb400 : (p.iOrig & 0xffff0000u) == 0xe92d0000u))
		{
		hprintf("CAPTURE %08x: hit %u needs a push at the block's start (%08x): capturing hit 1\n", aAddr, aNth, p.iOrig);
		p.iCaptureNth = 1;
		}
	return KErrNone;
	}

static TBool ProbeHit(hucontext* aUc)
	{
	TUint32 pc = aUc->mc.pc;
	for (TInt i = 0; i < ProbeCount; ++i)
		{
		SProbe& p = Probes[i];
		if (p.iAddr == pc && p.iCaptureNth)
			{
			++p.iHits;
			if (p.iHits == p.iCaptureNth)
				{
				CaptureWrite(aUc, p);
				p.iCaptureNth = 0;			// done: put the instruction back below
				if (p.iThumb)
					*(volatile TUint16*)p.iAddr = (TUint16)p.iOrig;
				else
					*(volatile TUint32*)p.iAddr = p.iOrig;
				hsys(SYS_ARM_cacheflush, p.iAddr, p.iAddr + 4, 0);
				return ETrue;
				}
			if (!EmulatePush(p, aUc))
				__crash();				// HostedAddCapture allows hits > 1 only on a push
			return ETrue;
			}
		if (p.iAddr == pc && p.iCondReg >= 0)
			{
			// conditional: log when it matches, and run the PUSH it replaced either way (stays armed)
			if (aUc->mc.r[p.iCondReg] == p.iCondVal && p.iLogged < 4)
				{
				++p.iLogged;
				++HostedProbeHits;
				hprintf("PROBE %08x hit (r%d = %x): lr %08x sp %08x r0 %08x r1 %08x r2 %08x r3 %08x\n", pc | 1,
				        p.iCondReg, p.iCondVal, aUc->mc.lr, aUc->mc.sp, aUc->mc.r[0], aUc->mc.r[1], aUc->mc.r[2],
				        aUc->mc.r[3]);
				const TUint32* st = (const TUint32*)aUc->mc.sp;
				for (TInt i = 0; i < 256; i += 8)
					hprintf("PROBE stack +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", i * 4, st[i], st[i + 1],
					        st[i + 2], st[i + 3], st[i + 4], st[i + 5], st[i + 6], st[i + 7]);
				}
			TUint32 list = p.iOrig & 0xff, withLr = p.iOrig & 0x100, n = __builtin_popcount(list) + (withLr ? 1 : 0);
			TUint32* sp = (TUint32*)(aUc->mc.sp - 4 * n);
			TInt k = 0;
			for (TInt r = 0; r < 8; ++r)
				if (list & (1 << r))
					sp[k++] = aUc->mc.r[r];
			if (withLr)
				sp[k++] = aUc->mc.lr;
			aUc->mc.sp = (TUint32)sp;
			aUc->mc.pc += 2;
			return ETrue;
			}
		if (p.iAddr == pc)
			{
			SLxThread* me = LxSelf();
			++HostedProbeHits;
			hprintf("PROBE %08x hit: lr %08x sp %08x r0 %08x r1 %08x r2 %08x r3 %08x thread %p\n", pc | p.iThumb,
			        aUc->mc.lr, aUc->mc.sp, aUc->mc.r[0], aUc->mc.r[1], aUc->mc.r[2], aUc->mc.r[3],
			        me ? me->iNThread : 0);
			hprintf("PROBE regs r4 %08x r5 %08x r6 %08x r7 %08x r8 %08x r9 %08x r10 %08x r11 %08x\n", aUc->mc.r[4],
			        aUc->mc.r[5], aUc->mc.r[6], aUc->mc.r[7], aUc->mc.r[8], aUc->mc.r[9], aUc->mc.r[10], aUc->mc.fp);
			// the stack above sp (call chain: return addresses among these words)
			const TUint32* st = (const TUint32*)aUc->mc.sp;
			for (TInt i = 0; i < 256; i += 8)
				hprintf("PROBE stack +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", i * 4, st[i], st[i + 1],
				        st[i + 2], st[i + 3], st[i + 4], st[i + 5], st[i + 6], st[i + 7]);
			if (p.iThumb)
				*(volatile TUint16*)p.iAddr = (TUint16)p.iOrig;
			else
				*(volatile TUint32*)p.iAddr = p.iOrig;
			hsys(SYS_ARM_cacheflush, p.iAddr, p.iAddr + 4, 0);	// I-cache coherence for the restored code
			return ETrue;
			}
		}
	return EFalse;
	}

// ARM11 (the phone's CPU) accepts encodings ARMv8 AArch32 rejects as UNDEFINED. Emulated here:
// - CLZ with its should-be-one fields (bits 19:16, 11:8) not all ones: ARM11 ignores them. N95 code has
//   0xe160201e (`clz r2, lr`, AknIconServer's runtime-copied rasterizer). Bug 2026-11-12: SIGILL, the
//   kernel faulted (AknIconServer is system-critical). Same as the ARM board's QEMU decoder patch
//   (docs/hacks.md). Regression: nk_exc.
static uint32_t& Reg(hsigcontext& c, TInt n)
	{
	return n < 11 ? c.r[n] : n == 11 ? c.fp : n == 12 ? c.ip : n == 13 ? c.sp : n == 14 ? c.lr : c.pc;
	}

static TBool CondPasses(TUint32 aCond, TUint32 aCpsr)
	{
	TBool n = aCpsr >> 31 & 1, z = aCpsr >> 30 & 1, cf = aCpsr >> 29 & 1, v = aCpsr >> 28 & 1;
	switch (aCond)
		{
	case 0: return z; case 1: return !z; case 2: return cf; case 3: return !cf;
	case 4: return n; case 5: return !n; case 6: return v; case 7: return !v;
	case 8: return cf && !z; case 9: return !cf || z; case 10: return n == v; case 11: return n != v;
	case 12: return !z && n == v; case 13: return z || n != v; default: return ETrue;
		}
	}

volatile TUint32 HostedArm11Emulated;	// instructions emulated (tests)

static TBool EmulateArm11(hucontext* aUc)
	{
	hsigcontext& c = aUc->mc;
	if (c.cpsr & 0x20)
		return EFalse;					// Thumb: none known
	TUint32 insn = *(const TUint32*)c.pc;
	if ((insn & 0x0ff000f0u) == 0x01600010u && (insn & 0xf0000000u) != 0xf0000000u)	// CLZ, any SBO bits
		{
		TInt rd = insn >> 12 & 15, rm = insn & 15;
		if (rd == 15 || rm == 15)
			return EFalse;				// unpredictable: leave it to the exception path
		if (CondPasses(insn >> 28, c.cpsr))
			Reg(c, rd) = Reg(c, rm) ? __builtin_clz(Reg(c, rm)) : 32;
		c.pc += 4;
		++HostedArm11Emulated;
		return ETrue;
		}
	return EFalse;
	}

volatile TUint32 HostedExecGrants;		// user data pages made executable on an instruction fetch

// memmodel.h KUserDataProt: with user data mapped read/write only, an instruction fetch from it (code run from a
// heap, a stack or static data, as the phone allows) faults here: the page becomes read/write/execute and the fetch is
// retried. Only for a fetch (the fault is at the PC, or the next halfword of a Thumb-2 instruction across a page), at
// a user address, on a page that is readable (a PROT_NONE page, decommitted or a guard, stays a fault).
TBool HostedExecGrant(TLinAddr aAddr, hucontext* aUc)
	{
	extern TInt HostedUserDataProt;
	if (HostedUserDataProt & PROT_EXEC)
		return EFalse;
	TLinAddr pc = aUc->mc.pc, page = aAddr & ~0xfffu;
	if (aAddr >= 0x80000000u || (page != (pc & ~0xfffu) && page != ((pc + 2) & ~0xfffu)))
		return EFalse;
	TUint32 word = 0;
	struct { TAny* b; TUint32 l; } local = { &word, 4 }, remote = { (TAny*)(aAddr & ~3u), 4 };
	if (hsys(SYS_process_vm_readv, hgetpid(), &local, 1, &remote, 1, 0) != 4)
		return EFalse;				// not readable: a real fault
	if (hsys(SYS_mprotect, page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0 &&
	    hsys(SYS_mprotect, page, 0x1000, PROT_READ | PROT_EXEC) != 0)
		return EFalse;
	++HostedExecGrants;
	return ETrue;
	}

// ---- a copy that survives a bad address (as Linux's copy_from_user and its exception table): a leaf routine that
// saves nothing, so a fault inside it (SIGSEGV or SIGBUS with the PC in [LxSafeCopyBegin, LxSafeCopyEnd)) resumes at
// LxSafeCopyEnd, which returns KErrBadDescriptor to its caller. Replaces process_vm_readv on ourselves (+ getpid) for
// the GL channel's reads and writes of the requester's memory (hgl.cpp): N9 2026-12-03, 5% of the CPU on a menu scroll
// in those two calls. Same reach as before: what this process can read or write at that moment.
extern "C" TInt LxCpuSafeCopy(TAny* aDst, const TAny* aSrc, TUint32 aLen);
extern "C" char LxSafeCopyBegin[], LxSafeCopyEnd[];
__asm__(
	"	.text\n"
	"	.arm\n"
	"	.align 2\n"
	"	.global LxCpuSafeCopy\n"
	"	.type LxCpuSafeCopy, %function\n"
	"LxCpuSafeCopy:\n"
	"	.global LxSafeCopyBegin\n"
	"LxSafeCopyBegin:\n"
	"	orr ip, r0, r1\n"
	"	tst ip, #3\n"
	"	bne 3f\n"				/* not both word-aligned: bytes */
	"1:	cmp r2, #8\n"
	"	blo 2f\n"
	"	ldmia r1!, {r3, ip}\n"
	"	stmia r0!, {r3, ip}\n"
	"	sub r2, r2, #8\n"
	"	b 1b\n"
	"2:	cmp r2, #4\n"
	"	blo 3f\n"
	"	ldr r3, [r1], #4\n"
	"	str r3, [r0], #4\n"
	"	sub r2, r2, #4\n"
	"3:	cmp r2, #0\n"
	"	beq 4f\n"
	"	ldrb r3, [r1], #1\n"
	"	strb r3, [r0], #1\n"
	"	sub r2, r2, #1\n"
	"	b 3b\n"
	"4:	mov r0, #0\n"
	"	bx lr\n"
	"	.global LxSafeCopyEnd\n"
	"LxSafeCopyEnd:\n"
	"	mvn r0, #37\n"			/* KErrBadDescriptor (-38) */
	"	bx lr\n"
	"	.size LxCpuSafeCopy, . - LxCpuSafeCopy\n");
TUint32 HostedSafeCopyFaults;			// bad addresses met by LxCpuSafeCopy (tests)

static TBool SafeCopyFault(TInt aSig, hucontext* aUc)
	{
	hsigcontext& c = aUc->mc;
	if ((aSig != SIGSEGV && aSig != SIGBUS) || (c.cpsr & 0x20) ||
	    c.pc < (TUint32)LxSafeCopyBegin || c.pc >= (TUint32)LxSafeCopyEnd)
		return EFalse;
	c.pc = (TUint32)LxSafeCopyEnd;
	++HostedSafeCopyFaults;
	return ETrue;
	}

TBool LxCpuFaultFixup(TInt aSig, hucontext* aUc)
	{
	if (SafeCopyFault(aSig, aUc))
		return ETrue;
	if (aSig == SIGILL && ProbeHit(aUc))
		return ETrue;
	if (aSig == SIGILL && EmulateArm11(aUc))
		return ETrue;
	return EFalse;
	}

// registers, the faulting code's frame chain (built with frame pointers; a looping chain = recursion) and the
// stack words; aStackLo: the thread's mapping (guard page first), 0 if unknown
void LxCpuDumpFault(hucontext* aUc, TLinAddr aFaultAddr, TLinAddr aStackLo)
	{
	hsigcontext& c = aUc->mc;
	hprintf("  pc %08x lr %08x sp %08x cpsr %08x%s\n", c.pc, c.lr, c.sp, c.cpsr,
	        aStackLo && aFaultAddr >= aStackLo && aFaultAddr < aStackLo + 0x1000 ? "  STACK OVERFLOW (guard page)" : "");
	for (TInt i = 0; i < 11; i += 4)
		hprintf("  r%d %08x %08x %08x %08x\n", i, c.r[i], c.r[i + 1], i + 2 < 11 ? c.r[i + 2] : c.fp, i + 3 < 11 ? c.r[i + 3] : c.ip);
	// frame chain of the faulting code (built with frame pointers); a looping chain = recursion
	hprintf("  frames:");
	TUint32* fp = (TUint32*)c.fp;
	for (TInt i = 0; i < 40 && fp && ((TUint32)fp & 3) == 0 && (TUint32)fp > 0x1000; ++i)
		{
		hprintf(" %08x", fp[1]);
		TUint32* next = (TUint32*)fp[0];
		if (next <= fp)
			break;
		fp = next;
		}
	hprintf("\n");
	TUint32* sp = (TUint32*)c.sp;
	if (aStackLo && c.sp - aStackLo < 0x1000 + 32)
		sp = (TUint32*)(aStackLo + 0x1000);	// overflowed: show the stack's lowest words
	hprintf("  stack %08x %08x %08x %08x %08x %08x %08x %08x\n", sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]);
	}
