// Hosted EKA2 kernel platform, 32-bit ARM: the exception trap's register save/restore (ckernel.cia's TExcTrap as an
// ARM setjmp), moved from kplat.cpp (hosted-arm64 P1), and the exception record <-> guest context conversion (P2; the
// entry into user code is guest/guest.cpp + guest/native since P2). Original work for qembian.
#include <kernel/kern_priv.h>
#include "plat_priv.h"

extern "C" {
void DefaultExcTrapHandler(TExcTrap* xt, DThread*, TAny*);
TInt HostedTrapFinish(TExcTrap* aTrap, TExcTrapHandler aHandler);
TInt HostedIpcTrapFinish(TIpcExcTrap* aTrap, DThread* aClient);
}

__asm__(
	".text\n .arm\n .balign 4\n"
	".global HostedTrapRestore\n HostedTrapRestore:\n"
	"	ldmia	r0, {r4-r11, sp, lr}\n"
	"	mov	r0, r1\n"
	"	bx	lr\n");

EXPORT_C __NAKED__ TInt TExcTrap::Trap()
	{
	asm("stmia r0, {r4-r11, sp, lr}");
	asm("ldr r1, =DefaultExcTrapHandler");
	asm("b HostedTrapFinish");
	}

EXPORT_C __NAKED__ TInt TExcTrap::Trap(TExcTrapHandler /*aHandler*/)
	{
	asm("stmia r0, {r4-r11, sp, lr}");
	asm("b HostedTrapFinish");
	}

__NAKED__ TInt TIpcExcTrap::Trap(DThread* /*aClient*/)
	{
	asm("stmia r0, {r4-r11, sp, lr}");
	asm("b HostedIpcTrapFinish");
	}

// User mode's registers in the exception record (ARM: the record holds them) <-> the guest context (guest/guest.h)
TBool HostedExcToGuest(const TWin32ExcInfo& aR, xg_context& aC)
	{
	memclr(&aC, sizeof(aC));
	for (TInt i = 0; i < 13; ++i)
		aC.r[i] = aR.iR[i];
	aC.r[13] = aR.iSp;
	aC.r[14] = aR.iLr;
	aC.r[15] = aR.iPc;
	aC.cpsr = (aR.iCpsr & (XG_CPSR_WRITABLE | XG_CPSR_T)) | XG_CPSR_USER;
	return ETrue;
	}

void HostedGuestToExc(const xg_context& aC, TWin32ExcInfo& aR)
	{
	for (TInt i = 0; i < 13; ++i)
		aR.iR[i] = aC.r[i];
	aR.iSp = aC.r[13];
	aR.iLr = aC.r[14];
	aR.iPc = aC.r[15];
	aR.iCpsr = (aR.iCpsr & ~(XG_CPSR_WRITABLE | XG_CPSR_T)) | (aC.cpsr & (XG_CPSR_WRITABLE | XG_CPSR_T));
	}

// the exception report of Exc::Dispatch, as the ARM kernel's ("Exc n Cpsr= FAR= ... R0..", serial log)
void HostedExcReport(const TWin32ExcInfo& aR, DThread* aT)
	{
	const TWin32ExcInfo* pR = &aR;
	DThread* pT = aT;
	// as the ARM kernel's exception report ("Exc n Cpsr= FAR= ... R0..", serial log)
	Kern::Printf("Exc signal %d addr %08x pc %08x lr %08x sp %08x cpsr %08x %s", pR->iExcCode, pR->iExcDataAddress,
	             pR->iPc, pR->iLr, pR->iSp, pR->iCpsr, (pR->iFlags & TWin32ExcInfo::EExcInKernel) ? "(kernel)" : "(user)");
	Kern::Printf(" R0=%08x R1=%08x R2=%08x R3=%08x R4=%08x R5=%08x R6=%08x R7=%08x", pR->iR[0], pR->iR[1], pR->iR[2],
	             pR->iR[3], pR->iR[4], pR->iR[5], pR->iR[6], pR->iR[7]);
	Kern::Printf(" R8=%08x R9=%08x R10=%08x R11=%08x R12=%08x thread %O", pR->iR[8], pR->iR[9], pR->iR[10], pR->iR[11],
	             pR->iR[12], pT);
	if (pR->iFlags & TWin32ExcInfo::EExcInKernel)
		{
		// the hosted kernel is built with frame pointers: its call chain (symbolise against the test binary)
		TUint32* fp = (TUint32*)pR->iR[11];
		TUint32 f[12];
		TInt n = 0;
		for (; n < 12 && fp && ((TUint32)fp & 3) == 0 && (TUint32)fp > 0x1000; ++n)
			{
			f[n] = fp[1];		// clang ARM frame (push {fp, lr}): [fp] = previous fp, [fp+4] = return address
			TUint32* next = (TUint32*)fp[0];
			if (next <= fp)
				{
				++n;
				break;
				}
			fp = next;
			}
		Kern::Printf(" frames: %08x %08x %08x %08x %08x %08x %08x %08x", n > 0 ? f[0] : 0, n > 1 ? f[1] : 0, n > 2 ? f[2] : 0,
		             n > 3 ? f[3] : 0, n > 4 ? f[4] : 0, n > 5 ? f[5] : 0, n > 6 ? f[6] : 0, n > 7 ? f[7] : 0);
		}
	}

void HostedExcFaultLine(const TWin32ExcInfo& aR)
	{
	hprintf("KERNEL EXCEPTION: signal %u addr %08x pc %08x lr %08x\n", aR.iExcCode, aR.iExcDataAddress, aR.iPc, aR.iLr);
	}
