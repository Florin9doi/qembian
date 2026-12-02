// bt/hctl.h - the HCI transport (HCTL) boundary of the Nokia 808 Bluetooth stack (Belle FP2 113.010.1508),
// declared from the binaries: hctl_base.dll (CHCTLBase, CHCTLUartBase, CHCTLUartPowerManager, CDelay) and
// h4plushciv2_hctl.dll (Nokia's H4+ HCTL for the BC02 UART, ECom interface 0x102056b9, impl 0x102056be).
// Owner: the h4plushciv2_hctl chunk-0 agent. Every declaration here is ours, from binary evidence (addresses in
// the comments); EPL headers were peeked for names only, nothing copied.
//
// Vtable slot numbers are the ones the callers use (byte offset / 4). "obj+0xNN" = byte offset in the object.

#ifndef RECOVERED_BT_HCTL_H
#define RECOVERED_BT_HCTL_H

#include <e32base.h>

class RLibrary;

// ---------------------------------------------------------------------------------------------------------------
// Interface uids the 808 HCTL answers in Interface(TUid)  (CH4PlusHctl::Interface @ 0x8086e336) [verified]
// ---------------------------------------------------------------------------------------------------------------
// RECOVERED DECLARATION: compare constants in 0x8086e336 and hctl_base ord4 0x8058182e
const TInt KRecHctlInterfaceUid          = 0x102736E9;  // -> MHCTLInterface at obj+0x0c
const TInt KRecHctlHardResetUid          = 0x1027407F;  // -> MHardResetInitiator at (obj+0x30)+0x08 (0 if no power ctrl)
const TInt KRecHctlPowerInterfaceUid     = 0x102797AB;  // -> MHCTLPowerInterface at (obj+0x30)+0x04 (0 if none)
const TInt KRecHctlNokiaVendorUid        = 0x102797AC;  // -> MH4PlusVendorInterface at obj+0x10 (Nokia's own) [name ours]
// Anything else -> NULL.
// ECom: interface 0x102056B9 (CHCTLBase::NewL, hctl_base ord13/14), the 808 impl 0x102056BE (proxy table 0x8086f490).

// Packet-type byte the HCTL writes in front of each outgoing frame (byte 0 of the caller's descriptor):
// RECOVERED DECLARATION: thunks 0x8086e3c8/e3d2/e3dc pass 1/2/3 to Write(0x8086e2fe); 0x8086e48c writes 8
enum TRecH4PacketType
	{
	ERecH4Command  = 1,
	ERecH4Acl      = 2,
	ERecH4Sco      = 3,
	ERecH4Event    = 4,
	ERecH4pNegotiation = 6,  // H4+ transport packet (baud handshake), see CBc02Link  [inferred: docs/research/hctl-bc02-808.md s4]
	ERecH4pAlive   = 7,      // H4+ transport packet  [inferred]
	ERecH4pVendor  = 8       // H4+ transport packet carried for the 0x102797ac client  [inferred]
	};

// Channel mask passed to MHCTLChannelObserver: the 808 HCTL always passes 7 (command|ACL|SCO).
const TUint KRecHctlAllChannels = 7;   // RECOVERED DECLARATION: literal 7 in 0x8086e2fe, 0x8086e370, 0x8086e37e

// ---------------------------------------------------------------------------------------------------------------
// Observers the stack gives the HCTL (slots as the HCTL calls them)
// ---------------------------------------------------------------------------------------------------------------
// RECOVERED DECLARATION: 0x8086e2d2 calls (obj+0x40)->slot0, 0x8086e2da ->slot1
class MRecHCTLDataObserver
	{
public:
	virtual void MhdoProcessAclData(const TDesC8& aData) = 0;            // slot 0
	virtual void MhdoProcessSynchronousData(const TDesC8& aData) = 0;    // slot 1
	};

// RECOVERED DECLARATION: 0x8086e2e2 calls (obj+0x44)->slot0
class MRecHCTLEventObserver
	{
public:
	virtual void MheoProcessEvent(const TDesC8& aEvent) = 0;             // slot 0
	};

// RECOVERED DECLARATION: 0x8086e370 calls (obj+0x38)->slot0(7) on power-on; 0x8086e2fe / 0x8086e37e ->slot1(7)
class MRecHCTLChannelObserver
	{
public:
	virtual void MhcoChannelOpen(TUint aChannels) = 0;                   // slot 0
	virtual void MhcoChannelClosed(TUint aChannels) = 0;                 // slot 1
	};

// RECOVERED DECLARATION: 0x8086e66e forwards to (obj+0x3c)->slot0, 0x8086e6a0 to ->slot1, 3 args each
// aState for power: 0 = on, 1 = off (power ctrl +0x20 == 1 means "off": writes refused -18 in 0x8086e2fe).
class MRecControllerStateObserver
	{
public:
	virtual void McsoProcessPowerChange(TInt aError, TInt aChangeType, TInt aState) = 0;          // slot 0
	virtual void McsoProcessHardResetPhaseChange(TInt aError, TInt aChangeType, TInt aState) = 0; // slot 1
	};

class MRecQdpPluginInterfaceFinder;   // opaque: the 808 HCTL ignores it (slot 10 is an empty function)

// ---------------------------------------------------------------------------------------------------------------
// MHCTLInterface (uid 0x102736E9), at obj+0x0c in the 808 HCTL; secondary vtable 0x8086f8e8 (11 slots)
// ---------------------------------------------------------------------------------------------------------------
// RECOVERED DECLARATION: vtable 0x8086f8e8 slots -> thunks to the primary implementations in vtable 0x8086f870
// slots 4..14. Results of the three writes: 0, -14 KErrInUse (previous frame of the same sender still pending,
// 0x8086f1ca), -18 KErrNotReady (controller powered off: power ctrl +0x20 == 1). Overheads: header 1, trailer 0
// for all three (byte 0 of every outgoing descriptor is overwritten with the H4 packet type).
class MRecHCTLInterface
	{
public:
	virtual TInt MhiWriteCommand(const TDesC8& aData) = 0;                                   // 0  0x8086e3ce -> 0x8086e3c8
	virtual TInt MhiWriteAclData(const TDesC8& aData) = 0;                                   // 1  0x8086e3d8 -> 0x8086e3d2
	virtual TInt MhiWriteSynchronousData(const TDesC8& aData) = 0;                           // 2  0x8086e3e2 -> 0x8086e3dc
	virtual void MhiGetAclDataTransportOverhead(TUint& aHeader, TUint& aTrailer) const = 0;  // 3  0x8086e3f0  (1, 0)
	virtual void MhiGetSynchronousDataTransportOverhead(TUint& aHeader, TUint& aTrailer) const = 0; // 4 0x8086e404 (1, 0)
	virtual void MhiGetCommandTransportOverhead(TUint& aHeader, TUint& aTrailer) const = 0;  // 5  0x8086e418  (1, 0)
	virtual void MhiSetDataObserver(MRecHCTLDataObserver& aObserver) = 0;                     // 6  0x8086e426 -> obj+0x40
	virtual void MhiSetEventObserver(MRecHCTLEventObserver& aObserver) = 0;                   // 7  0x8086e42e -> obj+0x44
	virtual void MhiSetChannelObserver(MRecHCTLChannelObserver& aObserver) = 0;               // 8  0x8086e436 -> obj+0x38
	virtual void MhiSetControllerStateObserver(MRecControllerStateObserver& aObserver) = 0;   // 9  0x8086e44c -> 0x8086e43a
	virtual void MhiSetQdpPluginInterfaceFinder(MRecQdpPluginInterfaceFinder& aFinder) = 0;   // 10 0x8086e452 (empty)
	};
// [inferred] the order of the three overhead getters is EPL's (all three return 1/0, so the binary cannot tell).

// MHCTLPowerInterface (uid 0x102797AB) and MHardResetInitiator (uid 0x1027407F): implemented by the HCTL's power
// controller object (obj+0x30, 0x24 bytes, built by 0x8086ef32; chunk 1). Slot order [inferred] from EPL names.
class MRecHCTLPowerInterface
	{
public:
	virtual TInt MhpiGetPower(TInt& aState) = 0;   // slot 0  [inferred]
	virtual TInt MhpiSetPower(TInt aState) = 0;    // slot 1  [inferred]
	};
class MRecHardResetInitiator
	{
public:
	virtual void MhriStartHardReset() = 0;         // slot 0  (hctl_base: MHardResetInitiator has 1 pure slot, vtable 0x80581c94)
	};

// Nokia's private interface (uid 0x102797AC) at obj+0x10, vtable 0x8086f91c (6 slots). Names ours.
// [inferred] client: Nokia's HCI-server/test path (it carries a client RMessage2 and completes it); the uid is the
// same number as EPL's hciserverclient.dll UID3, which suggests the HCI server is the caller.
class MRecH4PlusVendorInterface
	{
public:
	virtual void GetChipBytes(TUint& aByte0, TUint& aByte1) = 0;       // 0 0x8086e45e: link+0x34/+0x35 (bytes from the type-6 reply)
	virtual void SwitchToHighSpeed() = 0;                             // 1 0x8086e46c: link ConfigureAndWaitReady(3) = 4 Mbaud
	virtual TInt SendBreakSync() = 0;                                 // 2 0x8086e47a: BC02 DoRequest(2) synchronous [inferred name]
	virtual void SetVendorPacketObserver(TAny* aObserver) = 0;        // 3 0x8086e488: (obj+0x28 reader)+0x30 = aObserver
	virtual TInt WriteVendorPacket(const RMessage2& aMsg, TInt aParam) = 0; // 4 0x8086e546 -> 0x8086e48c (type 8, completes aMsg later)
	virtual void EndVendorMode() = 0;                                 // 5 0x8086e58e -> 0x8086e54a
	};

// ---------------------------------------------------------------------------------------------------------------
// HCTL-internal interfaces (implemented by the HCTL for its own helper objects)
// ---------------------------------------------------------------------------------------------------------------
// Sender observer at obj+0x14, vtable 0x8086f93c; senders are built with (obj+0x14) (0x8086f136) [verified]
// aSender: the sender object (CH4pSender, 0x34 bytes, chunk 1); link fields at sender+0x08 / +0x10.
class MRecH4pSenderObserver
	{
public:
	virtual void SenderWaiting(TAny* aSender) = 0;              // 0 0x8086e59c: queue at obj+0x4c (link sender+8)
	virtual void SenderNotWaiting(TAny* aSender) = 0;           // 1 0x8086e5b2: deque sender+8
	virtual void SenderPending(TAny* aSender) = 0;              // 2 0x8086e5c8: queue at obj+0x58 (link sender+0x10)
	virtual void SenderNotPending(TAny* aSender) = 0;           // 3 0x8086e5de: deque sender+0x10
	virtual void SendComplete(TInt aError, TInt aSenderKind) = 0; // 4 0x8086e66a -> 0x8086e5ea (kind 1 = HCI, 2 = vendor)
	};
// [inferred] names of slots 0..3: which queue means what is chunk 1's call order; only the queue offsets are verified.

// Controller-state observer the HCTL gives its power controller (obj+0x18, vtable 0x8086f958); the power controller
// stores it at its +0x10 (0x8086e43a). Same shape as MRecControllerStateObserver; the HCTL opens/closes its
// channels and forwards the call to the stack's observer (obj+0x3c).

// ---------------------------------------------------------------------------------------------------------------
// MHCIFrameLogger (hciframelogger.dll, uid2 0x10200D9E), loaded optionally by ConstructL 0x8086e114 [verified]
// ---------------------------------------------------------------------------------------------------------------
class MRecHCIFrameLogger
	{
public:
	virtual void LogFrame(TUint aFlags, const TDesC8& aFrame) = 0;  // slot 0
	virtual void SetLibrary(RLibrary& aLib) = 0;                    // slot 1 (+4) called after Lookup(1)
	virtual void GetLibrary(RLibrary& aLib) = 0;                    // slot 2 (+8) called in the destructor
	virtual void Initialise(TInt aDatalinkType) = 0;                // slot 3 (+0xc) called with 1001 (H1 datalink type)
	virtual void Release() = 0;                                     // slot 4 (+0x10) called in the destructor
	};
// RECOVERED DECLARATION: 0x8086e114 / 0x8086e234 call offsets +4, +0xc, +8, +0x10; the library name at 0x8086f960
// is L"hciframelogger.dll", the uid compared with Type()[1] is 0x10200d9e at 0x8086f498.

// ---------------------------------------------------------------------------------------------------------------
// CHCTLBase (hctl_base.dll), size 8 [verified: ord15 sets only the vptr; ord18 reads +4]
// ---------------------------------------------------------------------------------------------------------------
// vtable 0x80581ce0: 0 ~CHCTLBase (ord18 0x80581576), 1 deleting (ord16), 2 CBase::Extension_, 3 Interface (pure).
// RECOVERED DECLARATION: hctl_base ord13/14/15/16/18
class CRecHCTLBase : public CBase
	{
public:
	static CRecHCTLBase* NewL(TUid aImplementationUid);   // ord13: hciutil ord7(0x102056b9, aUid, key offset 4)
	static CRecHCTLBase* NewL();                          // ord14: hciutil ord8(0x102056b9, key offset 4) [inferred: default impl]
	~CRecHCTLBase();                                      // ord18 (ord17 = same body, other C++ dtor variant) [inferred]
	virtual TAny* Interface(TUid aUid) = 0;               // slot 3
protected:
	CRecHCTLBase();                                       // ord15
	TUid iInstanceId;                                     // +0x04 ECom destructor key (hciutil ord9 in the dtor)
	};

// ---------------------------------------------------------------------------------------------------------------
// CH4PlusHctl: the 808 HCTL (h4plushciv2_hctl.dll), AllocZ 0x98 (NewL 0x8086e214) [name ours]
// ---------------------------------------------------------------------------------------------------------------
// vtables (stamped by the constructor 0x8086e1c4 and again by the destructor 0x8086e234):
//   +0x00 0x8086f870  CBase/CHCTLBase primary, 28 slots:
//          0 ~dtor 0x8086e234  1 deleting 0x8086e2c6  2 Extension_ (euser)  3 Interface 0x8086e336
//          4..14 MHCTLInterface bodies (e3c8 e3d2 e3dc e3e6 e3fa e40e e422 e42a e432 e43a e450)
//          15..20 vendor bodies (e454 e462 e470 e47e e48c e54a)  21..25 sender-observer bodies (e592 e5a6 e5be e5d2 e5ea)
//          26..27 controller-state bodies (e66e e6a0)
//   +0x0c 0x8086f8e8  MHCTLInterface (this-0xc thunks; overhead getters are separate copies, not thunks)
//   +0x10 0x8086f91c  MRecH4PlusVendorInterface (this-0x10 thunks)
//   +0x14 0x8086f93c  MRecH4pSenderObserver (slots 0..3 own bodies indexed from +0x14, slot 4 thunk)
//   +0x18 0x8086f958  controller-state observer given to the power ctrl (this-0x18 thunks to e66e / e6a0)
// Note: slot 2 of the secondary MHCTLInterface table uses obj-relative offsets (+0x34 from +0xc = obj+0x40 etc.).
//
// Layout (offsets in the object):
//   +0x00 vptr                       +0x04 iInstanceId (CHCTLBase)        +0x08 [doubt] unused by chunk 0
//   +0x0c MHCTLInterface vptr        +0x10 vendor iface vptr               +0x14 sender-observer vptr
//   +0x18 controller-state vptr
//   +0x1c MRecHCIFrameLogger* iFrameLogger (NULL when hciframelogger.dll is absent / wrong uid)
//   +0x20 CH4pSender* iHciSender      (0x402-byte buffer, kind 1: commands, ACL and SCO all go through it)
//   +0x24 CH4pSender* iVendorSender   (0x108-byte buffer, kind 2: the 0x102797ac client's type-8 frames)
//   +0x28 CH4pReader* iReader         (0x8086ed18(this, link); demuxes received frames, chunk 1)
//   +0x2c CH4pWriter* iWriter         (0x8086ec24(this, link); the one UART write AO, chunk 1)
//   +0x30 CH4pPowerCtrl* iPowerCtrl   (0x8086ef32(link), 0x24 bytes: +4 MHCTLPowerInterface, +8 MHardResetInitiator,
//                                     +0x10 controller-state observer (= obj+0x18), +0x14 link, +0x1c reset-in-progress,
//                                     +0x20 power state (1 = off))
//   +0x34 CBc02Link* iLink            (0x8086e762, 0x4c bytes, the BC02 LDD channel + H4+ baud handshake)
//   +0x38 MRecHCTLChannelObserver*    +0x3c MRecControllerStateObserver*
//   +0x40 MRecHCTLDataObserver*       +0x44 MRecHCTLEventObserver*
//   +0x48 CH4pSender* iActiveSender   (which sender may write: set to iHciSender on power-on, 0 after EndVendorMode)
//   +0x4c TDblQue<sender> iWaiting (link offset 8)   +0x58 TDblQue<sender> iPending (link offset 0x10)
//   +0x64 RMessage2 iVendorMsg (0x28 bytes, copied with memcpy in 0x8086e48c; completed with the write result,
//                               or -44 KErrHardwareNotAvailable when the controller goes down, 0x8086e37e)
//   +0x8c RBuf8 iVendorBuf (CreateL(0x108); byte 0 = 8, client data from offset 1)
//   size 0x98
//
// CBc02Link (0x4c bytes, vtables 0x8086f764 / +4 0x8086f780 / +8 0x8086f78c) [name ours]:
//   +0x0c CH4pReader-side AO (cancelled on retry)  +0x10 writer used for the handshake  +0x14 observer (slot0(err) after
//   3 failed handshakes)  +0x18 CTimer-like watchdog (4 s, 0x8086f0ac(this+8))  +0x1c TBuf8<15> handshake frame
//   +0x34/+0x35 two bytes from the type-6 reply  +0x3c retry count  +0x40 RBusLogicalChannel (BC02.LDD)
//
// ---------------------------------------------------------------------------------------------------------------
// hctl_base.dll's UART helpers (exported; NOT used by the 808 HCTL, which imports only ord15 and ord17)
// ---------------------------------------------------------------------------------------------------------------
// CHCTLUartBase: CHCTLBase + MHCTLInterface (+0x0c, 11 pure slots, vtable 0x80581c60) + MHardResetInitiator (+0x10,
//   vtable 0x80581c94). vtable 0x80581c40: 0 dtor ord8, 1 D0 ord6, 2 Extension_, 3 Interface ord4 (answers only
//   0x102736e9 -> +0x0c), 4 ord3 (WaitForCts: 1 when a UART signal is up or comes within 5 s), 5 pure (ConfigureL,
//   called at the end of BaseConstructL ord1).  +0x24 RBusDevComm* iPort (heap, 0xc bytes)  +0x28 iPowerCtrlMode.
//   BaseConstructL(ini) reads [hctl] port, baud_rate, pwr_ctrl_mode (hciutil); OpenL: DoCreate(L"Comm", 1.0.7011, port).
// CHCTLUartPowerManager (CActive, 0x30, ord24 NewL(observer, uartbase)): +0x1c observer (slot0(TInt)), +0x20 state
//   toggled on each CTS edge, +0x24 CHCTLUartBase*, +0x28 signal word, +0x2c CDelay*.
// CDelay (CTimer, 0x28, ord9 NewL(TCallBack, priority)): +0x20 TCallBack.

#endif // RECOVERED_BT_HCTL_H
