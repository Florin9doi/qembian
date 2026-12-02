// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// wlanldd.ldd stand-in (H-wlan-hostbridge, docs/hostbridge/wlan.md): the 808's WLAN logical device "wlan" without an
// 802.11 MAC or a chip. The 808's WLAN engine (wlmserversrv.dll, unit 1) and NIF (wlannif.nif, unit 0) are unmodified;
// they see the channel interface the 808's own wlanldd.ldd gives (contract: src/recovered/wlanldd/README.md, the
// engine side src/recovered/wlmserversrv/README.md, the NIF side src/recovered/wlannif/README.md). The radio is the
// host-bridge service `wlan` (tools/hostbridge/services/wlan.py) reached in the kernel through hostbridge.ldd's
// kernel-client API (hostbridge_kern.h): scan results come back as 802.11 probe responses, the 4-way handshake runs
// between the 808's eapol and the service's authenticator over EAPOL frames, data are Ethernet II frames.
//
// Shared chunk (one for both units, 0x1d000 bytes, the 808's layout: positions are what the user sides compute):
//   [0, 0xdef0)          RX slots (ours: 34 x 0x640: TDataBuffer header 0x20 + frame), both units
//   0xdef0               the management side's TX TDataBuffer (data at +0x20, 0xa10 bytes)
//   0xe920               protocol-stack TX buffers (ours: 8 x 0x640)
//   0x1c8e8              RFrameXferBlock (management), 0x28 bytes: +0 kernel address, +4 user offset (user writes),
//                        +8 iTxOffset[4] (0 here), +0x18 the user's TX buffer pointer, +0x1c TX length 0xa10
//   0x1c910 (size-0x6f0) RFrameXferBlockProtocolStack: +0 kernel address, +4 user offset (the NIF writes)
// Everything else in the two transfer blocks is the original UMAC's bookkeeping, which no user side reads.
//
// Locking: every entry point and every host-bridge callback runs under the bridge's mutex (HbKern::Lock), in a
// critical section. Logs "SYBWLAN:" lines.
#include <kernel/kernel.h>
#include <kernel/kern_priv.h>
#include "hostbridge_kern.h"

namespace {

// ---------------------------------------------------------------- numbers (src/recovered/wlanldd/inc/wlanldd.h)
enum { EUnitEthernet = 0, EUnitMgmt = 1 };
enum { EMgmtReqNotify = 0, EMgmtReqFrame = 1, EMgmtReqSend = 2, EMgmtReqCommand = 3, EMgmtReqInitSystem = 4,
	   EMgmtReqFinitSystem = 5 };
enum { EMgmtSvInitBuffers = 0, EMgmtSvFreeBuffers = 1 };
const TInt KMgmtFastGetRxFrame = 0x0E000000;
enum { EMgmtCancelNotify = 1, EMgmtCancelFrame = 2 };
enum { EEthReqRead = 0, EEthReqResumeTx = 1 };
enum { EEthGetConfig = 0, EEthSvInitBuffers = 3, EEthSvFreeBuffers = 4 };
const TInt KEthFastAllocTxBuffer = 0x0F000000, KEthFastAddTxFrame = 0x0F000001, KEthFastGetRxFrame = 0x0F000002;
enum { EEthCancelRead = 2, EEthCancelResumeTx = 4 };
const TInt KCancelResult = KErrServerTerminated;	// what the 808's LDD completes cancelled requests with (README)

// OIDs (umacoidmsg numbering, verified in the engine: src/recovered/wlmserversrv/README.md)
const TUint32 KOidConnect = 0x0C000000, KOidStartIbss = 0x0C000001, KOidScan = 0x0C000002, KOidStopScan = 0x0C000003,
	KOidDisconnect = 0x0C000004, KOidGetLastRcpi = 0x0C000009, KOidDisableUserData = 0x0C00000A,
	KOidEnableUserData = 0x0C00000B, KOidAddCipherKey = 0x0C00000C, KOidGetFrameStatistics = 0x0C000014,
	KOidGetMacAddress = 0x0C000017;
const TInt KOidMsgLength = 0xa4;

// TIndication values the engine handles [inferred from the EPL enum order; the engine README lists the ones it acts on]
const TUint32 KIndMediaDisconnect = 0;
// the end of a scan: the engine's core ends its scan operation on this indication (core_am_indication_wlan_scan_complete),
// not on the SCAN command's completion, which only says "started" [V: engine indication table 0x81e704ae maps 11; the
// scan list stayed empty while we completed SCAN at the end without it, 2026-12-01]
const TUint32 KIndScanCompleted = 11;

// the host service `wlan` (tools/hostbridge/services/wlan.py)
enum { EOpInfo = 1, EOpScan = 2, EOpStopScan = 3, EOpConnect = 4, EOpDisconnect = 5, EOpTx = 6, EOpAddKey = 7,
	   EOpUserData = 8, EOpRcpi = 9 };
enum { ENoteBss = 0x20, ENoteFrame = 0x21, ENoteLinkDown = 0x22 };

// TDataBuffer (packed, 0x20 bytes)
const TInt KDbType = 0, KDbUp = 2, KDbRcpi = 3, KDbLength = 4, KDbDest = 8, KDbBufLength = 0xe, KDbOffset = 0x10,
	KDbBufOffset = 0x14, KDbFlags = 0x18, KDbNext = 0x1c, KDbHeader = 0x20;
const TUint16 KFrameEthernet = 0, KFrameDot11 = 1;

// the chunk
const TInt KChunkSize = 0x1d000;
const TInt KSlot = 0x640, KRxSlots = 34, KMgmtTxBuf = 0xdef0, KMgmtTxLen = 0xa10, KStackTxArea = 0xe920,
	KTxSlots = 8, KMgmtXfer = 0x1c8e8, KStackXfer = KChunkSize - 0x6f0;
const TInt KMaxFrame = KSlot - KDbHeader;	// 1568: an Ethernet frame (1514), a probe response up to this
const TInt KBacklog = 64;					// management frames waiting for a slot (scan bursts)

inline void Put16(TUint8* p, TUint16 v) { p[0] = (TUint8)v; p[1] = (TUint8)(v >> 8); }
inline void Put32(TUint8* p, TUint32 v) { Put16(p, (TUint16)v); Put16(p + 2, (TUint16)(v >> 16)); }
inline TUint16 Get16(const TUint8* p) { return (TUint16)(p[0] | p[1] << 8); }
inline TUint32 Get32(const TUint8* p) { return Get16(p) | (TUint32)Get16(p + 2) << 16; }

class DWlanChannel;

struct SPend
	{
	TRequestStatus* iStatus;
	DThread* iThread;
	TBool Busy() const { return iStatus != NULL; }
	void Set(DThread* aT, TRequestStatus* aS) { iThread = aT; iStatus = aS; aT->Open(); }
	void Complete(TInt aR)
		{
		if (!iStatus)
			return;
		DThread* t = iThread;
		Kern::RequestComplete(t, iStatus, aR);
		t->Close(NULL);
		iThread = NULL;
		}
	};

struct SBacklog
	{
	TUint16 iType;
	TUint8 iRcpi;
	TUint16 iLen;
	TUint8 iData[1];
	};

// ---------------------------------------------------------------- the radio (one per phone)

class DWlan : public MHbKernClient
	{
public:
	TInt OpenHost();
	// MHbKernClient (bridge mutex held, bridge DFC thread)
	virtual void HbOpened(TInt aResult);
	virtual void HbReply(TUint32 aId, TInt aStatus, const TUint8* aPay, TUint32 aLen);
	virtual void HbNotice(TUint32 aOp, TInt aStatus, const TUint8* aPay, TUint32 aLen);
	virtual void HbHostDown();
	// chunk
	TInt MakeChunk();
	void FreeChunkIfUnused();
	TUint8* Slot(TInt i) { return iKern + i * KSlot; }
	TBool QueueRx(TInt aUnit, TUint16 aType, TUint8 aRcpi, const TUint8* aFrame, TInt aLen);
	void FreeRxUser(DWlanChannel* aC, TUint32 aUser);
	TUint32 PopRx(DWlanChannel* aC);
	void DrainBacklog();
	void Indicate(TUint32 aInd);
	void CompleteCommand(TInt aR);
	TInt Send(TUint32 aOp, const TUint8* aPay, TUint32 aLen, TUint32* aId);
public:
	TUint32 iHb;					// host-bridge handle (0: not opened)
	TBool iHostUp;
	TUint8 iMac[6];
	TBool iHaveMac;
	DChunk* iChunk;
	TUint8* iKern;					// kernel address of the chunk
	TInt iChunkUsers;				// units that did InitBuffers
	TBool iSlotUsed[KRxSlots];
	TBool iTxUsed[KTxSlots];
	TInt iQueue[2][KRxSlots];		// per unit: RX slot numbers in arrival order
	TInt iQHead[2], iQCount[2];
	SBacklog* iBacklog[KBacklog];
	TInt iBlHead, iBlCount;
	DWlanChannel* iUnit[2];
	// the management command in progress (one at a time)
	SPend iCmd;
	TUint32 iCmdOid, iCmdId;
	TAny* iCmdOut;					// user pointer of the reply data (TOutBuf iData)
	TUint32 iCmdOutLen;
	TUint32 iInfoId;				// INFO request of InitSystem
	TUint32 iInd[8];
	TInt iIndCount;
	TUint32 iDropped, iTxFrames, iRxFrames;
	TUint32 iScanId;				// the host SCAN in progress (its SCAN command was completed when it started)
	TInt iScanDone;					// > 0: the host SCAN's reply is in; EScanCompleted waits until the engine fetched
									// the result frames (it stops listening at the indication)
	TUint32 iMgmtFetched;
	// scratch for a TX message: never on the stack (a user thread's supervisor stack is 4 KB; a 2.5 KB frame
	// buffer there overflowed it in the engine's thread, 2026-12-01); every user is under the bridge mutex
	TUint8 iTxMsg[4 + KMgmtTxLen];
	TUint8 iCmdPay[64 + 256];
	};

DWlan TheWlan;

class DWlanChannel : public DLogicalChannelBase
	{
public:
	virtual ~DWlanChannel();
	virtual TInt DoCreate(TInt aUnit, const TDesC8* aInfo, const TVersion& aVer);
	virtual TInt Request(TInt aFn, TAny* a1, TAny* a2);
	TInt DoRequest(DThread* aT, TInt aNo, TRequestStatus* aS, TAny* a1, TAny* a2);
	TInt DoControl(DThread* aT, TInt aFn, TAny* a1, TAny* a2);
	void DoCancel(TInt aMask);
	TInt Command(DThread* aT, TRequestStatus* aS, TAny* aMsg, TAny* aOut);
	TInt InitBuffers(DThread* aT, TAny* aInfo);
	void FreeBuffers();
	TUint32 User(const TUint8* aKern) const { return (TUint32)(aKern - TheWlan.iKern) + iUserBase; }
	TUint8* Kern(TUint32 aUser) const
		{
		TUint32 off = aUser - iUserBase;
		return iUserBase && off < (TUint32)KChunkSize ? TheWlan.iKern + off : NULL;
		}
public:
	TInt iUnitNo;
	DThread* iClient;
	TUint32 iUserBase;				// the chunk's address in the client's process (0: no buffers)
	SPend iNotify, iFrame, iRead, iResumeTx;
	TAny* iNotifyBuf;
	TBool iTxStopped;
	};

// ---------------------------------------------------------------- DWlan

TInt DWlan::OpenHost()
	{
	if (iHb)
		return KErrNone;
	TUint32 h = 0;
	TInt r = HbKern::Open(_L8("wlan"), *this, h);	// waits for the daemon's answer, outside the mutex
	if (r == KErrNone)
		{
		iHb = h;
		iHostUp = HbKern::State() != 0;
		}
	Kern::Printf("SYBWLAN: host service \"wlan\": %d%s", r, r == KErrNone && !iHostUp ? " (no daemon yet)" : "");
	return r;
	}

TInt DWlan::Send(TUint32 aOp, const TUint8* aPay, TUint32 aLen, TUint32* aId)
	{
	if (!iHb)
		return KErrNotReady;
	return HbKern::Request(iHb, aOp, aPay, aLen, aId);
	}

void DWlan::HbOpened(TInt aResult)
	{
	iHostUp = aResult == KErrNone;
	Kern::Printf("SYBWLAN: daemon back: %d", aResult);
	}

void DWlan::HbHostDown()
	{
	iHostUp = EFalse;
	Kern::Printf("SYBWLAN: daemon gone");
	if (iCmd.Busy())
		CompleteCommand(KErrNotReady);
	if (iInfoId && iUnit[EUnitMgmt])
		{
		iInfoId = 0;
		CompleteCommand(KErrNotReady);
		}
	if (iScanId)
		{
		iScanId = 0;
		Indicate(KIndScanCompleted);
		}
	Indicate(KIndMediaDisconnect);		// a connection the daemon held is gone with it
	}

void DWlan::CompleteCommand(TInt aR)
	{
	iCmdId = 0;
	iCmd.Complete(aR);
	}

void DWlan::HbReply(TUint32 aId, TInt aStatus, const TUint8* aPay, TUint32 aLen)
	{
	if (aId && aId == iScanId)
		{
		iScanId = 0;
		Kern::Printf("SYBWLAN: scan done: %d networks (%d), %d frames queued", aLen >= 2 ? Get16(aPay) : 0, aStatus,
					 iQCount[EUnitMgmt] + iBlCount);
		if (iQCount[EUnitMgmt] || iBlCount)
			iScanDone = 1;					// indicated by PopRx once the queue is empty
		else
			Indicate(KIndScanCompleted);
		return;
		}
	if (aId && aId == iInfoId)
		{
		iInfoId = 0;
		if (aStatus == KErrNone && aLen >= 6)
			{
			memcpy(iMac, aPay, 6);
			iHaveMac = ETrue;
			}
		Kern::Printf("SYBWLAN: InitSystem: MAC %02x:%02x:%02x:%02x:%02x:%02x (%d)", iMac[0], iMac[1], iMac[2], iMac[3],
					 iMac[4], iMac[5], aStatus);
		CompleteCommand(aStatus);
		return;
		}
	if (!aId || aId != iCmdId || !iCmd.Busy())
		return;								// a TX's or a cancelled command's
	TInt r = aStatus;
	if (iCmdOid == KOidGetLastRcpi && iCmdOut && aStatus == KErrNone && aLen >= 1)
		{
		TUint32 rcpi = aPay[0];
		Kern::ThreadRawWrite(iCmd.iThread, iCmdOut, &rcpi, Min<TUint32>(4, iCmdOutLen), NULL);
		}
	if (iCmdOid == KOidConnect)
		{
		// the engine reads a positive completion as the AP's 802.11 status code (rejected) and a negative one
		// through its error map (src/recovered/wlmserversrv/README.md section 2): a network the host cannot
		// join is "rejected, unspecified failure" (1), a security it cannot give "unsupported authentication" (13)
		Kern::Printf("SYBWLAN: connect: %d", aStatus);
		if (aStatus == KErrNotSupported)
			r = 13;
		else if (aStatus < 0 && aStatus != KErrNotReady)
			r = 1;
		}
	CompleteCommand(r);
	}

void DWlan::HbNotice(TUint32 aOp, TInt, const TUint8* aPay, TUint32 aLen)
	{
	if (aOp == ENoteBss && aLen > 4)
		QueueRx(EUnitMgmt, KFrameDot11, aPay[0], aPay + 4, aLen - 4);
	else if (aOp == ENoteFrame && aLen >= 14)
		{
		// EAPOL (and WAPI) frames go to the engine (its eapol), everything else to the IP stack
		const TUint16 type = (TUint16)(aPay[12] << 8 | aPay[13]);
		const TInt unit = type == 0x888e || type == 0x88b4 ? EUnitMgmt : EUnitEthernet;
		TBool ok = QueueRx(unit, KFrameEthernet, 0, aPay, aLen);
		if (unit == EUnitMgmt)
			Kern::Printf("SYBWLAN: EAPOL in, %d bytes: %s", aLen, ok ? "queued" : "DROPPED");
		}
	else if (aOp == ENoteLinkDown)
		{
		Kern::Printf("SYBWLAN: link down (reason %d)", aLen >= 4 ? (TInt)Get32(aPay) : -1);
		Indicate(KIndMediaDisconnect);
		}
	}

TInt DWlan::MakeChunk()
	{
	if (iChunk)
		return KErrNone;
	TChunkCreateInfo info;
	info.iType = TChunkCreateInfo::ESharedKernelMultiple;
	info.iMaxSize = KChunkSize;
	info.iMapAttr = EMapAttrCachedMax;
	info.iOwnsMemory = ETrue;
	info.iDestroyedDfc = NULL;
	TLinAddr kaddr = 0;
	TUint32 attr;
	TInt r = Kern::ChunkCreate(info, iChunk, kaddr, attr);
	if (r == KErrNone)
		r = Kern::ChunkCommit(iChunk, 0, KChunkSize);
	if (r != KErrNone)
		{
		if (iChunk)
			Kern::ChunkClose(iChunk);
		iChunk = NULL;
		return r;
		}
	iKern = (TUint8*)kaddr;
	memclr(iKern, KChunkSize);
	// the management side's TX buffer and the two transfer blocks
	TUint8* tx = iKern + KMgmtTxBuf;
	Put32(tx + KDbBufOffset, KDbHeader);
	Put16(tx + KDbBufLength, KMgmtTxLen);
	TUint8* x = iKern + KMgmtXfer;
	Put32(x + 0, (TUint32)x);
	Put32(x + 0x1c, KMgmtTxLen);
	x = iKern + KStackXfer;
	Put32(x + 0, (TUint32)x);
	for (TInt i = 0; i < KRxSlots; ++i)
		iSlotUsed[i] = EFalse;
	for (TInt i = 0; i < KTxSlots; ++i)
		iTxUsed[i] = EFalse;
	iQHead[0] = iQHead[1] = iQCount[0] = iQCount[1] = 0;
	return KErrNone;
	}

void DWlan::FreeChunkIfUnused()
	{
	if (iChunk && !iChunkUsers)
		{
		Kern::ChunkClose(iChunk);
		iChunk = NULL;
		iKern = NULL;
		while (iBlCount)
			{
			Kern::Free(iBacklog[iBlHead]);
			iBlHead = (iBlHead + 1) % KBacklog;
			--iBlCount;
			}
		}
	}

// one received frame into a free RX slot of the unit's queue; FALSE when the unit takes none or no slot is free
TBool DWlan::QueueRx(TInt aUnit, TUint16 aType, TUint8 aRcpi, const TUint8* aFrame, TInt aLen)
	{
	DWlanChannel* c = iUnit[aUnit];
	if (!c || !c->iUserBase || !iKern || aLen > KMaxFrame)
		{
		++iDropped;
		return EFalse;
		}
	TInt s = -1;
	for (TInt i = 0; i < KRxSlots && s < 0; ++i)
		if (!iSlotUsed[i])
			s = i;
	if (s < 0)
		{
		if (aUnit == EUnitMgmt && iBlCount < KBacklog)			// scan results and EAPOL wait for a slot
			{
			SBacklog* b = (SBacklog*)Kern::Alloc(sizeof(SBacklog) + aLen);
			if (b)
				{
				b->iType = aType;
				b->iRcpi = aRcpi;
				b->iLen = (TUint16)aLen;
				memcpy(b->iData, aFrame, aLen);
				iBacklog[(iBlHead + iBlCount++) % KBacklog] = b;
				return ETrue;
				}
			}
		if (!(iDropped++ & 63))
			Kern::Printf("SYBWLAN: RX full: frame dropped (%u)", iDropped);
		return EFalse;
		}
	iSlotUsed[s] = ETrue;
	TUint8* d = Slot(s);
	memclr(d, KDbHeader);
	Put16(d + KDbType, aType);
	d[KDbRcpi] = aRcpi;
	Put32(d + KDbLength, aLen);
	Put16(d + KDbBufLength, (TUint16)KMaxFrame);
	Put32(d + KDbBufOffset, KDbHeader);
	memcpy(d + KDbHeader, aFrame, aLen);
	iQueue[aUnit][(iQHead[aUnit] + iQCount[aUnit]++) % KRxSlots] = s;
	++iRxFrames;
	(aUnit == EUnitMgmt ? c->iFrame : c->iRead).Complete(KErrNone);
	return ETrue;
	}

void DWlan::DrainBacklog()
	{
	while (iBlCount)
		{
		SBacklog* b = iBacklog[iBlHead];
		TInt free = 0;
		for (TInt i = 0; i < KRxSlots; ++i)
			free += !iSlotUsed[i];
		if (!free)
			return;
		iBlHead = (iBlHead + 1) % KBacklog;
		--iBlCount;
		QueueRx(EUnitMgmt, b->iType, b->iRcpi, b->iData, b->iLen);
		Kern::Free(b);
		}
	}

void DWlan::FreeRxUser(DWlanChannel* aC, TUint32 aUser)
	{
	TUint8* k = aC->Kern(aUser);
	if (!k || k >= iKern + KRxSlots * KSlot || (k - iKern) % KSlot)
		return;
	iSlotUsed[(k - iKern) / KSlot] = EFalse;
	DrainBacklog();
	}

TUint32 DWlan::PopRx(DWlanChannel* aC)
	{
	const TInt u = aC->iUnitNo;
	if (!iQCount[u])
		{
		if (u == EUnitMgmt && iScanDone && !iBlCount)
			{
			iScanDone = 0;
			Kern::Printf("SYBWLAN: scan results fetched (%u frames so far): scan completed", iMgmtFetched);
			Indicate(KIndScanCompleted);
			}
		return 0;
		}
	TInt s = iQueue[u][iQHead[u]];
	if (u == EUnitMgmt)
		{
		++iMgmtFetched;
		if (Get16(Slot(s) + KDbType) == KFrameEthernet)
			Kern::Printf("SYBWLAN: engine fetched an EAPOL frame");
		}
	iQHead[u] = (iQHead[u] + 1) % KRxSlots;
	--iQCount[u];
	return aC->User(Slot(s));
	}

void DWlan::Indicate(TUint32 aInd)
	{
	DWlanChannel* c = iUnit[EUnitMgmt];
	if (!c)
		return;
	if (c->iNotify.Busy())
		{
		Kern::ThreadRawWrite(c->iNotify.iThread, c->iNotifyBuf, &aInd, 4, NULL);
		c->iNotify.Complete(KErrNone);
		}
	else if (iIndCount < 8)
		iInd[iIndCount++] = aInd;
	}

// ---------------------------------------------------------------- the channel

DWlanChannel::~DWlanChannel()
	{
	NKern::ThreadEnterCS();
	HbKern::Lock();
	if (TheWlan.iUnit[iUnitNo] == this)
		{
		iNotify.Complete(KErrCancel);
		iFrame.Complete(KErrCancel);
		iRead.Complete(KErrCancel);
		iResumeTx.Complete(KErrCancel);
		if (iUnitNo == EUnitMgmt)
			{
			if (TheWlan.iCmd.Busy())
				TheWlan.CompleteCommand(KErrCancel);
			TheWlan.iInfoId = 0;
			TheWlan.iScanId = 0;
			TheWlan.iScanDone = 0;
			TheWlan.iIndCount = 0;
			TheWlan.Send(EOpDisconnect, NULL, 0, NULL);
			}
		FreeBuffers();
		TheWlan.iUnit[iUnitNo] = NULL;
		if (!TheWlan.iUnit[EUnitEthernet] && !TheWlan.iUnit[EUnitMgmt] && TheWlan.iHb)
			{
			// the engine unloads the driver when WLAN is idle and our static state starts again at the next load:
			// the host channel must not outlive it (bug 2026-12-01: one leaked "wlan" channel per load, of 32)
			HbKern::Close(TheWlan.iHb);
			TheWlan.iHb = 0;
			}
		}
	HbKern::Unlock();
	if (iClient)
		iClient->Close(NULL);
	NKern::ThreadLeaveCS();
	}

TInt DWlanChannel::DoCreate(TInt aUnit, const TDesC8*, const TVersion& aVer)
	{
	if (!Kern::QueryVersionSupported(TVersion(1, 0, 0), aVer))
		return KErrNotSupported;
	if (aUnit != EUnitEthernet && aUnit != EUnitMgmt)
		return KErrPermissionDenied;
	TInt r = TheWlan.OpenHost();
	if (r != KErrNone)
		return r == KErrNotFound ? KErrNotSupported : r;		// no `wlan` service in this daemon
	iUnitNo = aUnit;
	HbKern::Lock();
	if (TheWlan.iUnit[aUnit])
		r = KErrInUse;
	else
		TheWlan.iUnit[aUnit] = this;
	HbKern::Unlock();
	if (r != KErrNone)
		return r;
	iClient = &Kern::CurrentThread();
	iClient->Open();
	Kern::Printf("SYBWLAN: unit %d opened by %O", aUnit, iClient);
	return KErrNone;
	}

TInt DWlanChannel::Request(TInt aFn, TAny* a1, TAny* a2)
	{
	DThread* t = &Kern::CurrentThread();
	NKern::ThreadEnterCS();
	HbKern::Lock();
	TInt r = KErrNone;
	if (aFn == (TInt)KMaxTInt)
		DoCancel((TInt)a1);
	else if (aFn < 0)
		{
		TUint32 args[2] = {0, 0};
		if (a2)
			Kern::ThreadRawRead(t, a2, args, sizeof(args));
		r = DoRequest(t, ~aFn, (TRequestStatus*)a1, (TAny*)args[0], (TAny*)args[1]);
		if (r != KErrNone)
			{
			TRequestStatus* s = (TRequestStatus*)a1;
			Kern::RequestComplete(t, s, r);
			r = KErrNone;
			}
		}
	else
		r = DoControl(t, aFn, a1, a2);
	HbKern::Unlock();
	NKern::ThreadLeaveCS();
	return r;
	}

TInt DWlanChannel::DoRequest(DThread* aT, TInt aNo, TRequestStatus* aS, TAny* a1, TAny* a2)
	{
	DWlan& w = TheWlan;
	if (iUnitNo == EUnitMgmt)
		switch (aNo)
			{
		case EMgmtReqNotify:
			if (iNotify.Busy())
				return KErrInUse;
			iNotifyBuf = a1;
			iNotify.Set(aT, aS);
			if (w.iIndCount)
				{
				TUint32 ind = w.iInd[0];
				for (TInt i = 1; i < w.iIndCount; ++i)
					w.iInd[i - 1] = w.iInd[i];
				--w.iIndCount;
				Kern::ThreadRawWrite(aT, a1, &ind, 4, NULL);
				iNotify.Complete(KErrNone);
				}
			return KErrNone;
		case EMgmtReqFrame:
			if (iFrame.Busy())
				return KErrInUse;
			iFrame.Set(aT, aS);
			if (w.iQCount[EUnitMgmt])
				iFrame.Complete(KErrNone);
			return KErrNone;
		case EMgmtReqSend:
			{
			// the frame the engine put in the management TX buffer (EAPOL from its eapol, or a test frame)
			if (!iUserBase)
				return KErrNotReady;
			const TUint8* d = w.iKern + KMgmtTxBuf;
			const TUint32 len = Get32(d + KDbLength), off = Get32(d + KDbOffset);
			const TInt32 boff = (TInt32)Get32(d + KDbBufOffset);
			if (len < 14 || boff < KDbHeader || boff + off + len > (TUint32)(KDbHeader + KMgmtTxLen))
				return KErrArgument;
			TUint8* msg = w.iTxMsg;
			Put16(msg, 1);					// TX flags: from the management side
			Put16(msg + 2, 0);
			memcpy(msg + 4, d + boff + off, len);
			TInt r = w.Send(EOpTx, msg, 4 + len, NULL);
			++w.iTxFrames;
			Kern::Printf("SYBWLAN: mgmt frame out, %d bytes, type %04x, frame type %d: %d", len,
						 d[boff + off + 12] << 8 | d[boff + off + 13], Get16(d + KDbType), r);
			// the engine waits for this request (synchronous send): always complete it; a frame lost with the
			// daemon (KErrNotReady) counts as sent, the handshake times out as on air. Bug 2026-12-01: completed only
			// on error, WlanServer hung after its first EAPOL frame
			Kern::RequestComplete(aT, aS, r == KErrNotReady ? KErrNone : r);
			return KErrNone;
			}
		case EMgmtReqCommand:
			return Command(aT, aS, a1, a2);
		case EMgmtReqInitSystem:
			{
			if (w.iCmd.Busy() || w.iInfoId)
				return KErrInUse;
			TUint32 id = 0;
			TInt r = w.Send(EOpInfo, NULL, 0, &id);
			if (r != KErrNone)
				{
				// no daemon: the radio loads anyway and sees no networks (empty scans, connects fail at once), so the
				// Wi-Fi app says "no networks" instead of searching until cancelled; the daemon's return re-opens the
				// channel (HbOpened) and the next scan works [2026-12-01]
				Kern::Printf("SYBWLAN: InitSystem: no daemon (%d): a radio without networks", r);
				Kern::RequestComplete(aT, aS, KErrNone);
				return KErrNone;
				}
			w.iInfoId = id;
			w.iCmd.Set(aT, aS);
			return KErrNone;
			}
		case EMgmtReqFinitSystem:
			w.Send(EOpDisconnect, NULL, 0, NULL);
			Kern::RequestComplete(aT, aS, KErrNone);
			return KErrNone;
			}
	else
		switch (aNo)
			{
		case EEthReqRead:
			if (iRead.Busy())
				return KErrInUse;
			iRead.Set(aT, aS);
			if (w.iQCount[EUnitEthernet])
				iRead.Complete(KErrNone);
			return KErrNone;
		case EEthReqResumeTx:
			if (iResumeTx.Busy())
				return KErrInUse;
			iResumeTx.Set(aT, aS);
			if (!iTxStopped)
				iResumeTx.Complete(KErrNone);
			return KErrNone;
			}
	return KErrNotSupported;
	}

// EWlanCommand: the OID message (0xa4 bytes) and the reply buffer {user ptr, len}
TInt DWlanChannel::Command(DThread* aT, TRequestStatus* aS, TAny* aMsg, TAny* aOut)
	{
	DWlan& w = TheWlan;
	if (w.iCmd.Busy() || w.iInfoId)
		return KErrInUse;
	TUint8 m[KOidMsgLength];
	TInt r = Kern::ThreadRawRead(aT, aMsg, m, sizeof(m));
	if (r != KErrNone)
		return r;
	TUint32 out[2] = {0, 0};
	if (aOut)
		Kern::ThreadRawRead(aT, aOut, out, sizeof(out));
	const TUint32 oid = Get32(m);
	if (oid != KOidScan && oid != KOidGetLastRcpi)
		Kern::Printf("SYBWLAN: OID %08x", oid);
	TUint8* pay = w.iCmdPay;
	TInt len = -1;					// >= 0: forward to the host with this payload
	TUint32 op = 0;
	switch (oid)
		{
	case KOidScan:
		{
		// TScanMsg: +4 mode, +8 TSSID {u32 length, u8 ssid[32]}
		TUint32 sl = Get32(m + 8);
		pay[0] = (TUint8)(sl <= 32 ? sl : 0);
		memcpy(pay + 1, m + 12, 32);
		op = EOpScan, len = 33;
		break;
		}
	case KOidStopScan:
		op = EOpStopScan, len = 0;
		break;
	case KOidConnect:
		{
		// TConnectMsg: +4 TSSID, +0x28 BSSID, +0x2e u16 auth alg, +0x30 encryption, +0x34 pairwise cipher,
		// +0x38 is infra, +0x3c/+0x40 scan response body, +0x44/+0x48 IEs for the association
		TUint32 sl = Get32(m + 4);
		memcpy(pay, m + 0x28, 6);
		pay[6] = (TUint8)(sl <= 32 ? sl : 0);
		memcpy(pay + 7, m + 8, 32);
		pay[39] = 0;
		Put16(pay + 40, Get16(m + 0x2e));
		Put16(pay + 42, 0);
		Put32(pay + 44, Get32(m + 0x30));
		Put32(pay + 48, Get32(m + 0x34));
		TUint32 ielen = Get16(m + 0x48);
		TAny* ie = (TAny*)Get32(m + 0x44);
		if (!ie || ielen > 256)
			ielen = 0;
		if (ielen && Kern::ThreadRawRead(aT, ie, pay + 54, ielen) != KErrNone)
			ielen = 0;
		Put16(pay + 52, (TUint16)ielen);
		op = EOpConnect, len = 54 + ielen;
		break;
		}
	case KOidStartIbss:
		return KErrNotSupported;			// ad-hoc networks: none here
	case KOidDisconnect:
		op = EOpDisconnect, len = 0;
		break;
	case KOidAddCipherKey:
		op = EOpAddKey, len = KOidMsgLength;	// the whole message: the host logs it and checks the pairwise key
		memcpy(pay, m, len);
		break;
	case KOidEnableUserData:
	case KOidDisableUserData:
		pay[0] = oid == KOidEnableUserData;
		op = EOpUserData, len = 1;
		break;
	case KOidGetLastRcpi:
		op = EOpRcpi, len = 0;
		break;
	case KOidGetMacAddress:
		if (out[0])
			Kern::ThreadRawWrite(aT, (TAny*)out[0], w.iMac, Min<TUint32>(6, out[1] ? out[1] : 6), NULL);
		break;
	case KOidGetFrameStatistics:
		if (out[0] && out[1] && out[1] <= sizeof(w.iCmdPay))
			{
			memclr(w.iCmdPay, out[1]);
			Kern::ThreadRawWrite(aT, (TAny*)out[0], w.iCmdPay, out[1], NULL);
			}
		break;
	default:
		break;								// configure, power mode, rate policies, ...: nothing to do
		}
	if (len < 0)
		{
		Kern::RequestComplete(aT, aS, KErrNone);	// answered here: no host round trip
		return KErrNone;
		}
	if (oid == KOidScan && w.iScanId)
		return KErrInUse;
	TUint32 id = 0;
	r = w.Send(op, pay, len, &id);
	if (r != KErrNone && oid == KOidScan)
		{
		Kern::RequestComplete(aT, aS, KErrNone);	// no daemon: an empty scan
		w.Indicate(KIndScanCompleted);
		return KErrNone;
		}
	if (r != KErrNone)
		{
		Kern::Printf("SYBWLAN: OID %08x: host %d", oid, r);
		return r == KErrNotReady ? KErrNotReady : KErrGeneral;
		}
	if (oid == KOidScan)
		{
		w.iScanId = id;						// results, then EScanCompleted (HbReply); the command says "started"
		w.iScanDone = 0;
		Kern::RequestComplete(aT, aS, KErrNone);
		return KErrNone;
		}
	w.iCmd.Set(aT, aS);
	w.iCmdOid = oid;
	w.iCmdId = id;
	w.iCmdOut = (TAny*)out[0];
	w.iCmdOutLen = out[1];
	return KErrNone;
	}

TInt DWlanChannel::InitBuffers(DThread* aT, TAny* aInfo)
	{
	DWlan& w = TheWlan;
	if (iUserBase)
		return KErrInUse;
	TInt r = w.MakeChunk();
	if (r != KErrNone)
		return r;
	TInt h = Kern::MakeHandleAndOpen(aT, (DObject*)w.iChunk);
	if (h < 0)
		return h;
	TInt32 info[2] = { h, KChunkSize };
	r = Kern::ThreadRawWrite(aT, aInfo, info, sizeof(info), NULL);
	if (r != KErrNone)
		return r;
	iUserBase = (TUint32)Kern::ChunkUserBase(w.iChunk, aT);
	++w.iChunkUsers;
	Kern::Printf("SYBWLAN: unit %d buffers at %08x (kernel %08x)", iUnitNo, iUserBase, w.iKern);
	return KErrNone;
	}

void DWlanChannel::FreeBuffers()
	{
	DWlan& w = TheWlan;
	if (!iUserBase)
		return;
	iUserBase = 0;
	// frames still queued for this unit, and its TX buffers, go back
	while (w.iQCount[iUnitNo])
		{
		w.iSlotUsed[w.iQueue[iUnitNo][w.iQHead[iUnitNo]]] = EFalse;
		w.iQHead[iUnitNo] = (w.iQHead[iUnitNo] + 1) % KRxSlots;
		--w.iQCount[iUnitNo];
		}
	if (iUnitNo == EUnitEthernet)
		for (TInt i = 0; i < KTxSlots; ++i)
			w.iTxUsed[i] = EFalse;
	if (--w.iChunkUsers == 0)
		w.FreeChunkIfUnused();
	}

TInt DWlanChannel::DoControl(DThread* aT, TInt aFn, TAny* a1, TAny*)
	{
	DWlan& w = TheWlan;
	if (iUnitNo == EUnitMgmt)
		{
		if (aFn == KMgmtFastGetRxFrame)
			{
			if (!iUserBase)
				return 0;
			if (a1)
				w.FreeRxUser(this, (TUint32)a1);
			return (TInt)w.PopRx(this);
			}
		if (aFn == EMgmtSvInitBuffers)
			return InitBuffers(aT, a1);
		if (aFn == EMgmtSvFreeBuffers)
			{
			FreeBuffers();
			return KErrNone;
			}
		return KErrNotSupported;
		}
	switch (aFn)
		{
	case KEthFastAllocTxBuffer:
		{
		if (!iUserBase || (TUint32)a1 > (TUint32)KMaxFrame)
			return 0;
		for (TInt i = 0; i < KTxSlots; ++i)
			if (!w.iTxUsed[i])
				{
				w.iTxUsed[i] = ETrue;
				TUint8* d = w.iKern + KStackTxArea + i * KSlot;
				memclr(d, KDbHeader);
				Put16(d + KDbBufLength, (TUint16)KMaxFrame);
				Put32(d + KDbBufOffset, KDbHeader);
				return (TInt)User(d);
				}
		iTxStopped = ETrue;
		return 0;
		}
	case KEthFastAddTxFrame:
		{
		TUint8* d = Kern((TUint32)a1);
		if (!d || d < w.iKern + KStackTxArea || d >= w.iKern + KStackTxArea + KTxSlots * KSlot ||
			(d - w.iKern - KStackTxArea) % KSlot)
			return 1;
		const TUint32 len = Get32(d + KDbLength), off = Get32(d + KDbOffset);
		TBool more = ETrue;
		if (len >= 14 && off + len <= (TUint32)KMaxFrame)
			{
			TUint8* msg = w.iTxMsg;
			Put16(msg, 0);
			Put16(msg + 2, 0);
			memcpy(msg + 4, d + KDbHeader + off, len);
			TInt r = w.Send(EOpTx, msg, 4 + len, NULL);
			if (r == KErrServerBusy)
				{
				++w.iDropped;
				more = EFalse;				// the bridge's ring is full: stop the flow until it drains
				iTxStopped = ETrue;
				}
			else
				++w.iTxFrames;
			}
		w.iTxUsed[(d - w.iKern - KStackTxArea) / KSlot] = EFalse;
		if (!more)
			{
			// nothing tells us when the ring drained: resume at once on the next ResumeTx after one more try
			iTxStopped = EFalse;
			}
		return more;
		}
	case KEthFastGetRxFrame:
		if (!iUserBase)
			return 0;
		if (a1)
			w.FreeRxUser(this, (TUint32)a1);
		return (TInt)w.PopRx(this);
	case EEthGetConfig:
		{
		// [inferred] no INFO answer yet (no daemon at InitSystem): the fake modem's fallback WLAN MAC (H-radio-addr),
		// the one the engine got from wlanhwinit in QEMU sessions; a zero MAC makes the NIF hold its binders back
		static const TUint8 KFallbackMac[6] = {0x02, 0x51, 0x4d, 0x00, 0x00, 0x01};
		TUint8 cfg[9] = {0, 0, 0};
		memcpy(cfg + 3, w.iHaveMac ? w.iMac : KFallbackMac, 6);
		return Kern::ThreadRawWrite(aT, a1, cfg, sizeof(cfg), NULL);
		}
	case EEthSvInitBuffers:
		return InitBuffers(aT, a1);
	case EEthSvFreeBuffers:
		FreeBuffers();
		return KErrNone;
		}
	return KErrNotSupported;
	}

void DWlanChannel::DoCancel(TInt aMask)
	{
	if (iUnitNo == EUnitMgmt)
		{
		if (aMask & EMgmtCancelNotify)
			iNotify.Complete(KCancelResult);
		if (aMask & EMgmtCancelFrame)
			iFrame.Complete(KCancelResult);
		}
	else
		{
		if (aMask & EEthCancelRead)
			iRead.Complete(KCancelResult);
		if (aMask & EEthCancelResumeTx)
			iResumeTx.Complete(KCancelResult);
		}
	}

// ---------------------------------------------------------------- the logical device

class DWlanDevice : public DLogicalDevice
	{
public:
	DWlanDevice()
		{
		iVersion = TVersion(1, 0, 0);
		iParseMask = KDeviceAllowUnit;		// no PDD (the 808's needs "wlan.phys"; ours has no chip)
		iUnitsMask = 0x3;
		}
	virtual TInt Install() { _LIT(KName, "wlan"); return SetName(&KName); }
	virtual void GetCaps(TDes8&) const {}
	virtual TInt Create(DLogicalChannelBase*& aChannel)
		{
		aChannel = new DWlanChannel;
		return aChannel ? KErrNone : KErrNoMemory;
		}
	};

} // namespace

DECLARE_STANDARD_LDD()
	{
	return new DWlanDevice;
	}
