// corehci.h - what Nokia's CoreHCI plug-in (h4plushciv2_corehci.dll, ECom interface 0x1027407a, impl 0x102736de)
// offers to the stack, the HCTL and the initialisor, and what it asks of them. Our own declarations from the 808
// binary (Belle FP2 113.010.1508), isolated from EPL: EPL headers were only peeked for interface names.
// Slot numbers are vtable slots (0 = first virtual). Evidence: src/recovered/h4plushciv2_corehci/src/slice_hctl.cpp.
// See also hctl.h (the HCTL side, owned by the hctl agent) and initialisor.h (the initialisor agent).
#ifndef REC_BT_COREHCI_H
#define REC_BT_COREHCI_H

#include <e32base.h>
#include "bt/hctl.h"

// RECOVERED DECLARATION: uids CoreHCI's Interface(TUid) answers (switch at 0x8086b6e2) and which sub-object.
const TInt KRecCoreHciPluginInterfaceUid   = 0x1027407A;  // ECom interface of CCoreHCIPlugin
const TInt KRecCoreHciImplUid              = 0x102736DE;  // h4plushciv2_corehci.dll
const TInt KRecCoreHciHctlProxyUid         = 0x102736E9;  // -> this+0x30: CoreHCI's own MHCTLInterface proxy (11 slots)
const TInt KRecCoreHciDataFramerUid        = 0x102736EA;  // -> this+0x18: MHCIDataFramer (4 slots)
const TInt KRecCoreHciCommandAllocatorUid  = 0x102736EB;  // -> this+0x14: MHCICommandAllocator (1 slot)
const TInt KRecCoreHciMCoreHciUid          = 0x10274076;  // -> this+0x28: MRecCoreHci (13 slots)
const TInt KRecCoreHciHardResetUid         = 0x1027407F;  // -> this+0x0c: MRecHardResetInitiator (forwards to the HCTL's)
const TInt KRecCoreHciH4pInitHelperUid     = 0x102797EC;  // -> this+0x34: MRecCoreHciH4pInitHelper (Nokia, 3 slots) [name ours]
const TInt KRecCoreHciUnknown38Uid         = 0x10286FCD;  // -> this+0x38: 1 slot, stores an observer at this+0xa4 [doubt: what]
// Forwarded to the initialisor's Interface(uid) (0 if no initialisor was loaded):
const TInt KRecInitControllerInitialisationUid = 0x1027407C; // MControllerInitialisationInterface
const TInt KRecInitAbortExtensionUid           = 0x10286A7F; // [inferred] abort extension (forwarded like 0x1027407C)
// Asked of the initialisor by CoreHCI (ConstructL 0x8086b2c6), mandatory once an initialisor exists:
const TInt KRecInitH4pHelperSinkUid            = 0x102710EC; // initialisor interface, slot 0 = SetH4pInitHelper(MRecCoreHciH4pInitHelper&) [name ours]
// ECom resolution (hciutil + hci.ini section "Plugins"):
const TInt KRecHctlEcomInterfaceUid       = 0x102056B9;  // CHCTLBase (hctl_base ord13 = NewL(TUid), ord14 = NewL())
const TInt KRecInitEcomImplUid            = 0x1027407D;  // initialisor_base ord1 = NewL(TUid), ord2 = NewL()

// RECOVERED DECLARATION: MCoreHci as the 808 CoreHCI implements it at this+0x28 (vtable 0x8086d144, 13 slots).
// Given to the initialisor by MControllerInitialisationInterface slot 4 (0x8086b2c6) and returned for 0x10274076.
class MRecHCICommandQueue;
class MRecPhysicalLinksState;
class MRecHCIDataEventObserver;
class MRecHCIDataObserver;
class MRecHCICommandEventObserver;
class MRecCoreHci
	{
public:
	virtual TInt MchSetOption(TUint aName, const TDesC8& aData) = 0;                 // 0  0x8086b984: KErrNotSupported
	virtual TInt MchGetOption(TUint aName, TDes8& aData) = 0;                        // 1  0x8086b990: KErrNotSupported
	virtual void MchIoctl(TUint aLevel, TUint aName, TDes8* aOption, TAny* aSap) = 0; // 2  0x8086b99c: empty
	virtual void MchCancelIoctl(TUint aLevel, TUint aName, TAny* aSap) = 0;          // 3  0x8086b9a0: empty
	virtual void MchSetHCICommandQueue(MRecHCICommandQueue& aQueue) = 0;             // 4  0x8086b9a4: +0x54
	virtual void MchSetPhysicalLinksState(MRecPhysicalLinksState& aState) = 0;       // 5  0x8086b9bc: +0x64
	virtual void MchSetHardResetInitiator(MRecHardResetInitiator& aInit) = 0;        // 6  0x8086b9ce: +0x40
	virtual void MchSetDataEventObserver(MRecHCIDataEventObserver& aObs) = 0;        // 7  0x8086b9d6: +0x4c
	virtual void MchSetDataObserver(MRecHCIDataObserver& aObs) = 0;                  // 8  0x8086b9de: +0x60
	virtual void MchSetCommandEventObserver(MRecHCICommandEventObserver& aObs) = 0;  // 9  0x8086b9e6: +0x50
	virtual void MchSetChannelObserver(MRecHCTLChannelObserver& aObs) = 0;           // 10 0x8086b9ee: +0x5c
	virtual void MchSetControllerStateObserver(MRecControllerStateObserver& aObs) = 0; // 11 0x8086b9f6: +0x48
	virtual TAny* MchHctlPluginInterface(TUid aUid) = 0;                             // 12 0x8086ba0c: HCTL->Interface(aUid)
	};

// RECOVERED DECLARATION: Nokia's H4+ initialisation helper CoreHCI gives the initialisor (this+0x34, vtable
// 0x8086d1c4, 3 slots; uid 0x102797EC; handed over through initialisor interface 0x102710EC slot 0). Each call is
// relayed to the HCTL's MRecH4PlusVendorInterface (uid 0x102797AC, hctl.h). Names ours.
class MRecCoreHciH4pInitHelper
	{
public:
	virtual void GetChipBytes(TUint& aByte0, TUint& aByte1) = 0;  // 0 0x8086ba60 -> HCTL 0x102797AC slot 0 [inferred args: decompiler dropped them]
	virtual void SwitchToHighSpeed() = 0;                        // 1 0x8086ba6c -> HCTL 0x102797AC slot 1 (re-queried each time)
	virtual void InitialisationComplete(TInt aError) = 0;        // 2 0x8086ba84: 0 -> HCTL 0x102797AC slot 5 + vendor set-up;
	                                                             //   error -> force power off (MhpiSetPower(1)) [inferred]
	};

// RECOVERED DECLARATION: Bluetooth power states as CoreHCI passes them to MHCTLPowerInterface::MhpiSetPower
// (0x8086af76: 1 when no client wants power; 0x8086b1ca: 1 after a failed initialisation).
enum TRecBTPowerState
	{
	ERecBTOn  = 0,   // [inferred] from the "no requester -> 1" rule
	ERecBTOff = 1
	};

#endif
