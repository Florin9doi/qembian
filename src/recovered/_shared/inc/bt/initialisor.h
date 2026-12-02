// initialisor.h - the controller-initialisation plug-in boundary as the Nokia 808 uses it
// (h4plushciv2_initialisor.dll, ECom interface 0x102736f6, impl 0x1027407d; base initialisor_base.dll).
// Our own declarations from the binary. Slot numbers are vtable slots of the sub-object the Interface(TUid)
// call returns (0 = first virtual). Evidence: src/recovered/h4plushciv2_initialisor/src/slice_init.cpp.
#ifndef REC_BT_INITIALISOR_H
#define REC_BT_INITIALISOR_H

#include <e32base.h>

class MRecCoreHciH4pInitHelper;   // corehci.h (CoreHCI this+0x34; GetChipBytes / SwitchToHighSpeed / InitialisationComplete)
class MRecCoreHci;                // corehci.h
class CRecHCICommandBase;         // commandsevents.dll command object (opaque here)
class TRecHCIEventBase;           // commandsevents.dll THCIEventBase (opaque here)

// RECOVERED DECLARATION: uids answered by the initialisor's Interface(TUid) (0x80870164, primary vtable slot 3).
const TInt KRecInitInterfaceUid        = 0x1027407C;  // -> this+0x0c  MRecControllerInitialisationInterface (5 slots)
const TInt KRecInitH4pHelperSinkUid2   = 0x102710EC;  // -> this+0x14  MRecInitH4pHelperSink (1 slot), corehci.h calls it KRecInitH4pHelperSinkUid
const TInt KRecInitAbortExtUid         = 0x10286A7F;  // -> this+0x1c  MRecControllerInitialisationAbort (1 slot)
const TInt KRecInitImplUid             = 0x1027407D;  // ECom implementation (ord1 table at 0x80870dac)

// RECOVERED DECLARATION: secondary vtable 0x8087a8d4 (this+0x0c); thunks 0x808703b6..0x808703e0 to primary slots 5..9.
class MRecControllerInitialisationInterface
	{
public:
	virtual void MciiPreResetCommand() = 0;                                   // 0 -> 0x8087038a
	virtual void MciiPostResetCommand() = 0;                                  // 1 -> 0x808703ba
	virtual void MciiSetHCICommandQueue(TAny& aCommandQueue) = 0;              // 2 -> 0x808703cc: this+0x2c
	virtual void MciiSetControllerInitialisationObserver(TAny& aObserver) = 0; // 3 -> 0x808703d4: this+0x30
	virtual void MciiSetCoreHci(MRecCoreHci& aCoreHci) = 0;                   // 4 -> 0x808703dc: this+0x34 (never used afterwards [inferred])
	};

// RECOVERED DECLARATION: what the initialisor calls on this+0x30 (the observer CoreHCI forwards to the stack).
class MRecControllerInitialisationObserver
	{
public:
	virtual void McioPreResetCommandComplete(TInt aError) = 0;   // slot 0: 0x80870002
	virtual void McioPostResetCommandComplete(TInt aError) = 0;  // slot 1: 0x80870326, catch at 0x8086ffd4
	};

// RECOVERED DECLARATION: vtable 0x8087a900 (this+0x14), uid 0x102710EC; thunk 0x808704c4 -> 0x808704c0.
class MRecInitH4pHelperSink
	{
public:
	virtual void SetH4pInitHelper(MRecCoreHciH4pInitHelper& aHelper) = 0;    // 0: this+0x38
	};

// RECOVERED DECLARATION: vtable 0x8087a918 (this+0x1c), uid 0x10286A7F; thunk 0x80870420 -> 0x808703e4 [inferred].
class MRecControllerInitialisationAbort
	{
public:
	virtual void MciaeiAbortInitialisation() = 0;  // 0
	};

// RECOVERED DECLARATION: bt_v2.prt command queue as the initialisor calls it (this+0x2c, vtable+0x14 at 0x80870266).
// Only slot 5 is used. Name and return value [inferred] from the call: (command, client at this+0x10).
class MRecHCICommandQueueClient;
class MRecInitHCICommandQueue
	{
public:
	virtual void Slot0() = 0; virtual void Slot1() = 0; virtual void Slot2() = 0;
	virtual void Slot3() = 0; virtual void Slot4() = 0;
	virtual TUint MhcqAddInitCommandL(CRecHCICommandBase* aCommand, MRecHCICommandQueueClient& aClient) = 0; // 5
	};

// RECOVERED DECLARATION: vtable 0x8087a8f0 (this+0x10); thunks 0x8087049a -> 0x8087042e, 0x808704bc -> 0x8087049e.
class MRecHCICommandQueueClient
	{
public:
	virtual void MhcqcCommandEventReceived(const TRecHCIEventBase& aEvent, const CRecHCICommandBase* aCommand) = 0; // 0
	virtual void MhcqcCommandErrored(TInt aError, const CRecHCICommandBase* aCommand) = 0;                         // 1
	};

// RECOVERED DECLARATION: one record of the initialisor's command scripts (0x80870284 reads them):
// byte 0 = record kind (always 1, never read), bytes 1..2 = opcode (little endian), byte 3 = payload length,
// then the payload. Records follow each other without padding.
struct TRecInitScriptRecord
	{
	TUint8 iKind;        // 0x01 in every record [verified: 312 + 2 + 1 records]
	TUint8 iOpcode[2];   // LittleEndian::Get16
	TUint8 iLength;
	// TUint8 iPayload[iLength];
	};

#endif
