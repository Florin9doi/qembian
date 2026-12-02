// nk_exc64 (arm64 ILP32; the a64 twin of tests/nk_exc.cpp, hosted-arm64 P1): a hardware exception in kernel code on a
// nanothread reaches its exception handler through the signal handler and the arm64 exception trampoline
// (nkern/linux/a64/ncthrd_cpu.cpp). The handler sees the signal, the address and the registers (the record's arm64
// layout), changes x0 and the pc (skips the load); execution resumes with every other register and the flags intact:
// the resume branches through x18 after restoring sp from the record (arm64 cannot load sp or pc from memory).
#include <nk_priv.h>

static NThread Initial;
static volatile TInt Calls;
static volatile TUint64 SeenX19, SeenSp, SeenPc;
static volatile TUint32 SeenSig, SeenAddr, SeenFlags;
extern volatile TUint32 HostedExceptions;

static void ExcHandler(TAny* aContext, NThread*)
	{
	TWin32ExcInfo& x = *(TWin32ExcInfo*)aContext;
	++Calls;
	SeenSig = x.iExcCode;
	SeenAddr = x.iExcDataAddress;
	SeenX19 = x.iX[19];
	SeenSp = x.iSp;
	SeenPc = x.iPc;
	SeenFlags = x.iFlags;
	x.iX[0] = 0x600d0000 + Calls;		// the "result" of the faulting load
	x.iPc += 4;							// skip it
	}

static const SNThreadHandlers Handlers = { NULL, NULL, &ExcHandler, NULL };

// x0 = *(0x140) with x19-x22 (callee-saved, 64-bit values) and the flags set beforehand; returns x0, the x19-x22 sum
// (upper halves included), Z and C after the fault
__attribute__((noinline)) static TUint64 A64Fault(TUint64& aSum, TUint32& aZc, TUint64& aSp)
	{
	TUint64 r0, sum, zc, sp;
	__asm__ volatile(
		"	mov	x19, #0x11\n	movk	x19, #0x1111, lsl #48\n	mov	x20, #0x22\n	mov	x21, #0x44\n	mov	x22, #0x88\n"
		"	mov	x0, #0x140\n"
		"	mov	%3, sp\n"
		"	cmp	x0, x0\n"						// Z = 1, C = 1
		"	ldr	x0, [x0]\n"						// faults
		"	cset	%1, eq\n	cset	x9, cs\n	orr	%1, %1, x9, lsl #1\n"	// Z and C kept?
		"	add	%2, x19, x20\n	add	%2, %2, x21\n	add	%2, %2, x22\n"
		"	mov	%0, x0\n"
		: "=r"(r0), "=&r"(zc), "=&r"(sum), "=&r"(sp) : : "x0", "x9", "x19", "x20", "x21", "x22", "cc", "memory");
	aSum = sum;
	aZc = (TUint32)zc;
	aSp = sp;
	return r0;
	}

int main(int, char**)
	{
	SNThreadCreateInfo info;
	memclr(&info, sizeof(info));
	info.iTimeslice = -1;
	info.iHandlers = &Handlers;
	NTimerQ::Init1(1000);
	NKern::Init(&Initial, info);
	TUint64 sum = 0, sp = 0;
	TUint32 zc = 0;
	TUint64 r = A64Fault(sum, zc, sp);
	HCHECK(Calls == 1 && HostedExceptions == 1, "an arm64 load from 0x140 reached the exception handler (%d)", Calls);
	HCHECK(SeenSig == SIGSEGV && SeenAddr == 0x140, "signal %u, data address %08x", SeenSig, SeenAddr);
	HCHECK(SeenX19 == 0x1111000000000011ull, "the record holds the faulting 64-bit registers (x19 %08x%08x)",
	       (TUint32)(SeenX19 >> 32), (TUint32)SeenX19);
	HCHECK(SeenSp == sp && SeenPc > 0xd0000000u && SeenPc < 0x100000000ull, "the record's sp and pc (%08x, %08x)",
	       (TUint32)SeenSp, (TUint32)SeenPc);
	HCHECK(r == 0x600d0001, "resumed after the load with the handler's x0 (%08x)", (TUint32)r);
	HCHECK(sum == 0x1111000000000011ull + 0x22 + 0x44 + 0x88, "x19-x22 intact, upper halves too");
	HCHECK(zc == 3, "flags intact (Z, C: %u)", zc);
	HCHECK(SeenFlags == TWin32ExcInfo::EExcInKernel, "the initial thread runs 'in the kernel': EExcInKernel (%x)", SeenFlags);
	HCHECK(!TheScheduler.iKernCSLocked, "the kernel is unlocked again");
	// a second fault: the path is reusable (the record and the gap below sp again)
	r = A64Fault(sum, zc, sp);
	HCHECK(Calls == 2 && r == 0x600d0002 && zc == 3, "a second fault resumes as well (%08x)", (TUint32)r);
	return htest_done();
	}
