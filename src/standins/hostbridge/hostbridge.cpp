// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hostbridge.ldd: one channel from Symbian adaptation plug-ins to the Linux host (docs/hosted-eka2/host-bridge.md).
// Not a stand-in for a phone driver: our own, used by our replacement adaptation modules through hostbridge.dll
// (RHostBridge, hostbridge.h). The device (QEMU syborg_hostbridge.c, hosted hhostbridge.cpp) forwards the messages
// to hostbridged; the protocol is hostbridge_proto.h (= src/qemu-syborg/hw/arm/syborg_hostbridge.h).
//
// One logical channel per RHostBridge::Open(service): the channel gets a number, the OPEN is answered by the daemon
// (KErrNotFound: no such service; KErrNotReady: no daemon now, the channel stays and is opened again at HOSTUP).
// Requests carry an id (returned to the client); the reply completes the client's TRequestStatus and fills its output
// descriptor. Cancel(id) completes the request at once with KErrCancel and tells the host; a late reply is dropped.
// NOTIFY messages are queued per channel (16 at most, the oldest dropped) and complete an outstanding Notify.
// HOSTDOWN completes every outstanding request with KErrNotReady. Closing the channel (Close, or the process dying:
// its handle is closed by the kernel) completes what is outstanding with KErrCancel and sends CLOSE.
// The ring: 0x11000 bytes of physical RAM (header page, TX 32 KB, RX 32 KB), IRQ 17, one DFC thread; one mutex.
// Logs "SYBHB:" lines.
#include <kernel/kernel.h>
#include "syborg.h"
#include "hostbridge.h"
#include "hostbridge_proto.h"
#include "hostbridge_kern.h"

namespace {

const TInt KMaxChannels = 32;
const TInt KMaxPending = 16;				// outstanding requests per channel
const TInt KMaxNotices = 16;				// queued notifications per channel
const TUint32 KAreaSize = 0x11000, KTxo = 0x1000, KTxs = 0x8000, KRxo = 0x9000, KRxs = 0x8000;
const TInt KOpenWaitTicks = 3000;			// 3 s at the 1 ms tick: the daemon answers OPEN at once
_LIT(KName, "HostBridge");

static inline TUint32 Reg(TInt aReg) { return ReadReg(KHwSVPSnapDevice, aReg); }
static inline void SetReg(TInt aReg, TUint32 aV) { WriteReg(KHwSVPSnapDevice, aReg, aV); }

struct SPending
	{
	TUint32 iId;
	TRequestStatus* iStatus;
	DThread* iThread;			// opened: alive until completion even if the thread dies
	TAny* iOut;
	};

struct SNotice
	{
	TUint32 iLen;				// THostBridgeNotice + payload bytes
	TUint8 iData[1];
	};

// one open service channel: a user channel (DHostBridgeChannel) or a kernel client's (DHbKernEndpoint,
// hostbridge_kern.h); the device dispatches the daemon's messages to it, under iLock in the DFC thread
class THbEndpoint
	{
public:
	virtual void Reply(const HbHeader& aH, const TUint8* aPay) = 0;
	virtual void Notice(const HbHeader& aH, const TUint8* aPay) = 0;
	virtual void HostDown() = 0;
	virtual void Reopen() = 0;
	TUint32 iChannel;
	};

class DHostBridge : public DLogicalDevice
	{
public:
	DHostBridge();
	virtual TInt Install();
	TInt DoInstall();
	virtual void GetCaps(TDes8&) const {}
	virtual TInt Create(DLogicalChannelBase*& aChannel);
	// all below: caller holds iLock
	TInt Send(TUint32 aType, TUint32 aChannel, TUint32 aId, TUint32 aOp, const TUint8* aPay, TUint32 aLen);
	TUint32 NewId() { if (++iNextId == 0) ++iNextId; return iNextId; }
	THbEndpoint* Find(TUint32 aChannel);
	TInt AddEndpoint(THbEndpoint* aE);		// a new channel number and a slot; KErrOverflow
	void RemoveEndpoint(THbEndpoint* aE);
	void Drain();
	static void Isr(TAny* aPtr);
	static void DfcFn(TAny* aPtr);
	static void Mem(void* aCtx, unsigned aOff, void* aBuf, unsigned aLen, int aWrite);
public:
	DMutex* iLock;
	TBool iReady;					// the device is there and took the ring
	TDynamicDfcQue* iDfcQ;
	TDfc iDfc;
	DPlatChunkHw* iChunk;
	TPhysAddr iPhys;
	TUint8* iArea;
	TUint32 iNextId, iNextChannel;
	THbEndpoint* iChannels[KMaxChannels];
	TUint8 iMsg[HB_MAX_MSG + 4];	// the message being built or read
	TUint32 iLate;					// replies for no pending request (cancelled, or the channel closed)
	};

DHostBridge* TheBridge;

class DHostBridgeChannel : public DLogicalChannelBase, public THbEndpoint
	{
public:
	DHostBridgeChannel(DHostBridge* aB) : iB(aB) {}
	virtual ~DHostBridgeChannel();
	virtual TInt DoCreate(TInt aUnit, const TDesC8* aInfo, const TVersion& aVer);
	virtual TInt Request(TInt aFn, TAny* a1, TAny* a2);
	// caller holds iB->iLock
	void Reply(const HbHeader& aH, const TUint8* aPay);
	void Notice(const HbHeader& aH, const TUint8* aPay);
	void HostDown();
	void Reopen();
	void Complete(SPending& aP, TInt aReason);
	void TryNotify();
private:
	TInt DoRequest(DThread* aT, const SHostBridgeRequestArgs& aA);
	TInt DoCancelId(TUint32 aId);
public:
	DHostBridge* iB;
	TBuf8<HB_MAX_SERVICE> iService;
	TBool iOpen;					// the daemon said yes (or the channel waits for one)
	// the OPEN handshake (DoCreate waits on iOpenSem)
	DSemaphore* iOpenSem;
	TUint32 iOpenId;
	TInt iOpenResult;
	TBool iOpenWaiting;
	TUint32 iReopenId;
	SPending iReq[KMaxPending];
	// notifications
	TRequestStatus* iNotifyStatus;
	DThread* iNotifyThread;
	TAny* iNotifyBuf;
	SNotice* iQueue[KMaxNotices];
	TInt iQHead, iQCount;
	TUint32 iNoticesLost;
	};

// ---------------------------------------------------------------- device

DHostBridge::DHostBridge() : iDfc(DfcFn, this, 1)
	{
	iVersion = TVersion(KHostBridgeMajor, KHostBridgeMinor, KHostBridgeBuild);
	iParseMask = KDeviceAllowInfo;
	}

void DHostBridge::Mem(void* aCtx, unsigned aOff, void* aBuf, unsigned aLen, int aWrite)
	{
	DHostBridge* b = (DHostBridge*)aCtx;
	if (aWrite)
		memcpy(b->iArea + aOff, aBuf, aLen);
	else
		memcpy(aBuf, b->iArea + aOff, aLen);
	}

TInt DHostBridge::Install()
	{
	if (TheBridge)
		return KErrAlreadyExists;		// installed already (a kernel client's HbKern::Open, Bridge() below, or a load)
	TheBridge = this;
	TInt r = DoInstall();
	if (r != KErrNone)
		TheBridge = NULL;				// the kernel deletes this object
	return r;
	}

TInt DHostBridge::DoInstall()
	{
	TInt r = Kern::MutexCreate(iLock, KName, KMutexOrdGeneral0);
	if (r != KErrNone)
		return r;
	TUint32 id = Reg(HB_R_ID);
	if (id != SYBORG_ID_HOSTBRIDGE)
		{
		Kern::Printf("SYBHB: no syborg-hostbridge device (id %08x): every channel answers KErrNotReady", id);
		return SetName(&KName);
		}
	r = Epoc::AllocPhysicalRam(KAreaSize, iPhys, 12);
	if (r == KErrNone)
		r = DPlatChunkHw::New(iChunk, iPhys, KAreaSize, EMapAttrSupRw | EMapAttrFullyBlocking);
	if (r == KErrNone)
		r = Kern::DynamicDfcQCreate(iDfcQ, 27, _L8("HostBridgeDfc"));
	if (r != KErrNone)
		{
		Kern::Printf("SYBHB: ring/DFC set-up failed (%d)", r);
		return r;
		}
	iArea = (TUint8*)iChunk->LinearAddress();
	memclr(iArea, HB_RING_HDR);
	hb_set_area32(Mem, this, HB_RING_O_MAGIC, HB_RING_MAGIC);
	hb_set_area32(Mem, this, HB_RING_O_TX_OFF, KTxo);
	hb_set_area32(Mem, this, HB_RING_O_TX_SIZE, KTxs);
	hb_set_area32(Mem, this, HB_RING_O_RX_OFF, KRxo);
	hb_set_area32(Mem, this, HB_RING_O_RX_SIZE, KRxs);
	iDfc.SetDfcQ(iDfcQ);
	r = Interrupt::Bind(SYBORG_HOSTBRIDGE_IRQ, Isr, this);
	if (r != KErrNone)
		return r;
	SetReg(HB_R_RING_BASE, iPhys);
	SetReg(HB_R_RING_SIZE, KAreaSize);
	TUint32 st = Reg(HB_R_RING_STATUS);
	iReady = st == HB_RING_OK;
	SetReg(HB_R_INT_ENABLE, HB_INT_RX);
	Interrupt::Enable(SYBORG_HOSTBRIDGE_IRQ);
	Kern::Printf("SYBHB: install: ring %08x+%x status %d, daemon %s", iPhys, KAreaSize, st,
				 Reg(HB_R_CONNECTED) ? "connected" : "not connected");
	return SetName(&KName);
	}

TInt DHostBridge::Create(DLogicalChannelBase*& aChannel)
	{
	aChannel = new DHostBridgeChannel(this);
	return aChannel ? KErrNone : KErrNoMemory;
	}

TInt DHostBridge::AddEndpoint(THbEndpoint* aE)
	{
	for (TInt i = 0; i < KMaxChannels; ++i)
		if (!iChannels[i])
			{
			if (++iNextChannel == 0)
				++iNextChannel;
			aE->iChannel = iNextChannel;
			iChannels[i] = aE;
			return KErrNone;
			}
	return KErrOverflow;
	}

void DHostBridge::RemoveEndpoint(THbEndpoint* aE)
	{
	for (TInt i = 0; i < KMaxChannels; ++i)
		if (iChannels[i] == aE)
			{
			iChannels[i] = NULL;
			Send(HB_CLOSE, aE->iChannel, 0, 0, NULL, 0);
			}
	}

THbEndpoint* DHostBridge::Find(TUint32 aChannel)
	{
	for (TInt i = 0; i < KMaxChannels; ++i)
		if (iChannels[i] && iChannels[i]->iChannel == aChannel)
			return iChannels[i];
	return NULL;
	}

// one message into the TX ring and the doorbell; KErrServerBusy when the ring stays full
TInt DHostBridge::Send(TUint32 aType, TUint32 aChannel, TUint32 aId, TUint32 aOp, const TUint8* aPay, TUint32 aLen)
	{
	if (!iReady)
		return KErrNotReady;
	const TUint32 need = hb_pad4(HB_HDR + aLen);
	for (TInt attempt = 0; ; ++attempt)
		{
		TUint32 head = hb_area32(Mem, this, HB_RING_O_TX_HEAD), tail = hb_area32(Mem, this, HB_RING_O_TX_TAIL);
		if (KTxs - (head - tail) >= need)
			{
			HbHeader h = { HB_VERSION, (unsigned short)aType, aChannel, aId, aOp, 0, aLen };
			TUint8 hb[HB_HDR];
			hb_encode(hb, &h);
			hb_ring_copy(Mem, this, KTxo, KTxs, head, hb, HB_HDR, 1);
			if (aLen)
				hb_ring_copy(Mem, this, KTxo, KTxs, head + HB_HDR, (void*)aPay, aLen, 1);
			TUint8 pad[4] = {0, 0, 0, 0};
			if (need > HB_HDR + aLen)
				hb_ring_copy(Mem, this, KTxo, KTxs, head + HB_HDR + aLen, pad, need - HB_HDR - aLen, 1);
			hb_set_area32(Mem, this, HB_RING_O_TX_HEAD, head + need);
			SetReg(HB_R_DOORBELL, 1);
			return KErrNone;
			}
		if (attempt == 2)
			return KErrServerBusy;
		SetReg(HB_R_DOORBELL, 1);			// the device drains it (QEMU: unless the socket is full)
		}
	}

void DHostBridge::Isr(TAny* aPtr)
	{
	DHostBridge* b = (DHostBridge*)aPtr;
	SetReg(HB_R_INT_ACK, HB_INT_RX);
	b->iDfc.Add();
	}

void DHostBridge::DfcFn(TAny* aPtr)
	{
	DHostBridge* b = (DHostBridge*)aPtr;
	NKern::ThreadEnterCS();
	Kern::MutexWait(*b->iLock);
	b->Drain();
	Kern::MutexSignal(*b->iLock);
	NKern::ThreadLeaveCS();
	}

// every message in the RX ring
void DHostBridge::Drain()
	{
	TBool any = EFalse;
	for (;;)
		{
		TUint32 head = hb_area32(Mem, this, HB_RING_O_RX_HEAD), tail = hb_area32(Mem, this, HB_RING_O_RX_TAIL);
		TUint32 used = head - tail;
		if (!used)
			break;
		any = ETrue;
		HbHeader h;
		TUint8 hb[HB_HDR];
		if (used > KRxs || used < HB_HDR || (used & 3))
			{
			Kern::Printf("SYBHB: RX ring inconsistent (head %u tail %u): skipped", head, tail);
			hb_set_area32(Mem, this, HB_RING_O_RX_TAIL, head);
			break;
			}
		hb_ring_copy(Mem, this, KRxo, KRxs, tail, hb, HB_HDR, 0);
		hb_decode(hb, &h);
		if (h.version != HB_VERSION || h.length > HB_MAX_PAYLOAD || h.length > used - HB_HDR)
			{
			Kern::Printf("SYBHB: RX message v%d type %d length %u bad: ring skipped", h.version, h.type, h.length);
			hb_set_area32(Mem, this, HB_RING_O_RX_TAIL, head);
			break;
			}
		hb_ring_copy(Mem, this, KRxo, KRxs, tail + HB_HDR, iMsg, h.length, 0);
		hb_set_area32(Mem, this, HB_RING_O_RX_TAIL, tail + hb_pad4(HB_HDR + h.length));
		if (h.type == HB_HOSTDOWN || h.type == HB_HOSTUP)
			{
			Kern::Printf("SYBHB: daemon %s", h.type == HB_HOSTUP ? "connected" : "gone");
			for (TInt i = 0; i < KMaxChannels; ++i)
				if (iChannels[i])
					h.type == HB_HOSTUP ? iChannels[i]->Reopen() : iChannels[i]->HostDown();
			continue;
			}
		THbEndpoint* c = Find(h.channel);
		if (!c)
			{
			++iLate;
			continue;
			}
		if (h.type == HB_REPLY)
			c->Reply(h, iMsg);
		else if (h.type == HB_NOTIFY)
			c->Notice(h, iMsg);
		}
	if (any)
		SetReg(HB_R_DOORBELL, 1);		// RX space freed: the device may have more waiting
	}

// ---------------------------------------------------------------- channel

TInt DHostBridgeChannel::DoCreate(TInt, const TDesC8* aInfo, const TVersion& aVer)
	{
	if (!Kern::QueryVersionSupported(TVersion(KHostBridgeMajor, KHostBridgeMinor, KHostBridgeBuild), aVer))
		return KErrNotSupported;
	if (!aInfo)
		return KErrArgument;
	DThread* t = &Kern::CurrentThread();
	TInt r = Kern::ThreadDesRead(t, aInfo, iService, 0, KChunkShiftBy0);
	if (r != KErrNone)
		return r == KErrOverflow ? KErrArgument : r;
	if (iService.Length() == 0)
		return KErrArgument;
	_LIT(KSem, "HostBridgeOpen");
	r = Kern::SemaphoreCreate(iOpenSem, KSem, 0);
	if (r != KErrNone)
		return r;
	Kern::MutexWait(*iB->iLock);
	r = iB->AddEndpoint(this);
	if (r != KErrNone)
		{
		Kern::MutexSignal(*iB->iLock);
		return r;
		}
	iOpenId = iB->NewId();
	iOpenResult = KErrNotReady;
	iOpenWaiting = ETrue;
	r = iB->Send(HB_OPEN, iChannel, iOpenId, 0, iService.Ptr(), iService.Length());
	Kern::MutexSignal(*iB->iLock);
	if (r == KErrNone)
		{
		// the reply (or the device's KErrNotReady) arrives through the DFC
		if (Kern::SemaphoreWait(*iOpenSem, KOpenWaitTicks) != KErrNone)
			Kern::Printf("SYBHB: open %S: no answer in 3 s", &iService);
		}
	Kern::MutexWait(*iB->iLock);
	iOpenWaiting = EFalse;
	r = r == KErrNone ? iOpenResult : r;
	if (r == KErrNotReady)
		r = KErrNone;					// no daemon now: kept, opened again at HOSTUP
	else
		iOpen = r == KErrNone;
	if (r != KErrNone)
		{
		for (TInt i = 0; i < KMaxChannels; ++i)
			if (iB->iChannels[i] == this)
				iB->iChannels[i] = NULL;
		}
	Kern::MutexSignal(*iB->iLock);
	Kern::Printf("SYBHB: open \"%S\" channel %u by %O: %d%s", &iService, iChannel, t, r,
				 r == KErrNone && !iOpen ? " (no daemon yet)" : "");
	return r;
	}

DHostBridgeChannel::~DHostBridgeChannel()
	{
	if (iB && iB->iLock && iChannel)
		{
		NKern::ThreadEnterCS();
		Kern::MutexWait(*iB->iLock);
		iB->RemoveEndpoint(this);
		for (TInt i = 0; i < KMaxPending; ++i)
			if (iReq[i].iStatus)
				Complete(iReq[i], KErrCancel);
		if (iNotifyStatus)
			{
			Kern::RequestComplete(iNotifyThread, iNotifyStatus, KErrCancel);
			iNotifyThread->Close(NULL);
			}
		while (iQCount)
			{
			Kern::Free(iQueue[iQHead]);
			iQHead = (iQHead + 1) % KMaxNotices;
			--iQCount;
			}
		Kern::MutexSignal(*iB->iLock);
		NKern::ThreadLeaveCS();
		Kern::Printf("SYBHB: close channel %u \"%S\"", iChannel, &iService);
		}
	if (iOpenSem)
		Kern::SafeClose((DObject*&)iOpenSem, NULL);
	}

void DHostBridgeChannel::Complete(SPending& aP, TInt aReason)
	{
	Kern::RequestComplete(aP.iThread, aP.iStatus, aReason);	// nulls iStatus
	aP.iThread->Close(NULL);
	aP.iThread = NULL;
	aP.iId = 0;
	}

void DHostBridgeChannel::Reply(const HbHeader& aH, const TUint8* aPay)
	{
	if (iOpenWaiting && aH.id == iOpenId)
		{
		iOpenResult = aH.status;
		Kern::SemaphoreSignal(*iOpenSem);
		return;
		}
	if (aH.id == iReopenId && iReopenId)
		{
		iReopenId = 0;
		iOpen = aH.status == KErrNone;
		Kern::Printf("SYBHB: channel %u \"%S\" opened again: %d", iChannel, &iService, aH.status);
		return;
		}
	for (TInt i = 0; i < KMaxPending; ++i)
		if (iReq[i].iStatus && iReq[i].iId == aH.id)
			{
			TInt r = aH.status;
			if (iReq[i].iOut)
				{
				TInt max = Kern::ThreadGetDesMaxLength(iReq[i].iThread, iReq[i].iOut);
				TInt n = (TInt)aH.length;
				if (max >= 0 && n > max)
					{
					n = max;
					if (r == KErrNone)
						r = KErrOverflow;
					}
				TPtrC8 d(aPay, n);
				TInt w = max < 0 ? max : Kern::ThreadDesWrite(iReq[i].iThread, iReq[i].iOut, d, 0, KChunkShiftBy0, NULL);
				if (w != KErrNone && r >= KErrNone)
					r = w;
				}
			Complete(iReq[i], r);
			return;
			}
	++iB->iLate;			// cancelled before its reply: dropped
	}

void DHostBridgeChannel::Notice(const HbHeader& aH, const TUint8* aPay)
	{
	if (iQCount == KMaxNotices)
		{
		Kern::Free(iQueue[iQHead]);
		iQHead = (iQHead + 1) % KMaxNotices;
		--iQCount;
		if (!(iNoticesLost++ & 63))
			Kern::Printf("SYBHB: channel %u: notification queue full, oldest dropped (%u)", iChannel, iNoticesLost);
		}
	const TUint32 len = sizeof(THostBridgeNotice) + aH.length;
	SNotice* n = (SNotice*)Kern::Alloc(sizeof(TUint32) + len);
	if (!n)
		{
		++iNoticesLost;
		return;
		}
	n->iLen = len;
	THostBridgeNotice hdr = { aH.op, aH.status };
	memcpy(n->iData, &hdr, sizeof hdr);
	memcpy(n->iData + sizeof hdr, aPay, aH.length);
	iQueue[(iQHead + iQCount) % KMaxNotices] = n;
	++iQCount;
	TryNotify();
	}

void DHostBridgeChannel::TryNotify()
	{
	if (!iNotifyStatus || !iQCount)
		return;
	SNotice* n = iQueue[iQHead];
	iQHead = (iQHead + 1) % KMaxNotices;
	--iQCount;
	TInt max = Kern::ThreadGetDesMaxLength(iNotifyThread, iNotifyBuf);
	TInt len = (TInt)n->iLen, r = KErrNone;
	if (max >= 0 && len > max)
		{
		len = max;
		r = KErrOverflow;
		}
	TPtrC8 d(n->iData, len);
	TInt w = max < 0 ? max : Kern::ThreadDesWrite(iNotifyThread, iNotifyBuf, d, 0, KChunkShiftBy0, NULL);
	Kern::Free(n);
	DThread* t = iNotifyThread;
	Kern::RequestComplete(t, iNotifyStatus, w != KErrNone ? w : r);
	t->Close(NULL);
	iNotifyThread = NULL;
	}

void DHostBridgeChannel::HostDown()
	{
	for (TInt i = 0; i < KMaxPending; ++i)
		if (iReq[i].iStatus)
			Complete(iReq[i], KErrNotReady);
	if (iOpenWaiting)
		{
		iOpenResult = KErrNotReady;
		Kern::SemaphoreSignal(*iOpenSem);
		}
	iOpen = EFalse;
	iReopenId = 0;
	}

void DHostBridgeChannel::Reopen()
	{
	if (iOpenWaiting)
		return;							// its OPEN answers it
	iReopenId = iB->NewId();
	iB->Send(HB_OPEN, iChannel, iReopenId, 0, iService.Ptr(), iService.Length());
	}

TInt DHostBridgeChannel::DoRequest(DThread* aT, const SHostBridgeRequestArgs& aA)
	{
	TInt slot = -1;
	for (TInt i = 0; i < KMaxPending && slot < 0; ++i)
		if (!iReq[i].iStatus)
			slot = i;
	if (slot < 0)
		return KErrOverflow;
	TPtr8 in(iB->iMsg, 0, HB_MAX_PAYLOAD);
	if (aA.iIn)
		{
		TInt len = Kern::ThreadGetDesLength(aT, aA.iIn);
		if (len < 0)
			return len;
		if (len > HB_MAX_PAYLOAD)
			return KErrTooBig;
		TInt r = Kern::ThreadDesRead(aT, aA.iIn, in, 0, KChunkShiftBy0);
		if (r != KErrNone)
			return r;
		}
	if (aA.iOut)
		{
		TInt max = Kern::ThreadGetDesMaxLength(aT, aA.iOut);
		if (max < 0)
			return max;
		}
	const TUint32 id = iB->NewId();
	TInt r = iB->Send(HB_REQUEST, iChannel, id, aA.iOp, in.Ptr(), in.Length());
	if (r != KErrNone)
		return r;
	if (aT->Open() != KErrNone)
		return KErrDied;
	SPending& p = iReq[slot];
	p.iId = id;
	p.iStatus = aA.iStatus;
	p.iThread = aT;
	p.iOut = aA.iOut;
	return (TInt)id;
	}

TInt DHostBridgeChannel::DoCancelId(TUint32 aId)
	{
	for (TInt i = 0; i < KMaxPending; ++i)
		if (iReq[i].iStatus && iReq[i].iId == aId)
			{
			Complete(iReq[i], KErrCancel);
			iB->Send(HB_CANCEL, iChannel, aId, 0, NULL, 0);
			return KErrNone;
			}
	return KErrNotFound;
	}

TInt DHostBridgeChannel::Request(TInt aFn, TAny* a1, TAny* a2)
	{
	DThread* t = &Kern::CurrentThread();
	NKern::ThreadEnterCS();
	Kern::MutexWait(*iB->iLock);
	TInt r = KErrNone;
	if (aFn == (TInt)KMaxTInt)							// DoCancel(mask)
		{
		if (((TUint)a1 & EHbCancelNotify) && iNotifyStatus)
			{
			DThread* nt = iNotifyThread;
			Kern::RequestComplete(nt, iNotifyStatus, KErrCancel);
			nt->Close(NULL);
			iNotifyThread = NULL;
			}
		}
	else if (aFn < 0)									// DoRequest(n, status, a1, a2): a2 -> { a1, a2 }
		{
		TRequestStatus* s = (TRequestStatus*)a1;
		TUint32 args[2] = {0, 0};
		if (a2)
			Kern::ThreadRawRead(t, a2, args, sizeof(args));
		if (~aFn != EHbReqNotify)
			Kern::RequestComplete(t, s, KErrNotSupported);
		else if (iNotifyStatus)
			Kern::RequestComplete(t, s, KErrInUse);
		else if (t->Open() != KErrNone)
			Kern::RequestComplete(t, s, KErrDied);
		else
			{
			iNotifyStatus = s;
			iNotifyThread = t;
			iNotifyBuf = (TAny*)args[0];
			TryNotify();
			}
		}
	else if (aFn == EHbCtlRequest)
		{
		SHostBridgeRequestArgs a;
		r = Kern::ThreadRawRead(t, a1, &a, sizeof(a));
		if (r == KErrNone)
			r = DoRequest(t, a);
		}
	else if (aFn == EHbCtlCancel)
		r = DoCancelId((TUint32)a1);
	else if (aFn == EHbCtlState)
		r = (iB->iReady && Reg(HB_R_CONNECTED) ? EHbStateConnected : 0) | (iOpen ? EHbStateOpen : 0);
	else
		r = KErrNotSupported;
	Kern::MutexSignal(*iB->iLock);
	NKern::ThreadLeaveCS();
	return r;
	}

// ---------------------------------------------------------------- kernel clients (hostbridge_kern.h)

class DHbKernEndpoint : public THbEndpoint
	{
public:
	virtual void Reply(const HbHeader& aH, const TUint8* aPay)
		{
		if ((iOpenWaiting || iReopenId) && (aH.id == iOpenId || aH.id == iReopenId))
			{
			iOpen = aH.status == KErrNone;
			iOpenResult = aH.status;
			iReopenId = 0;
			if (iOpenWaiting)
				Kern::SemaphoreSignal(*iOpenSem);
			else
				iClient->HbOpened(aH.status);
			return;
			}
		iClient->HbReply(aH.id, aH.status, aPay, aH.length);
		}
	virtual void Notice(const HbHeader& aH, const TUint8* aPay) { iClient->HbNotice(aH.op, aH.status, aPay, aH.length); }
	virtual void HostDown()
		{
		iOpen = EFalse;
		iReopenId = 0;
		if (iOpenWaiting)
			{
			iOpenResult = KErrNotReady;
			Kern::SemaphoreSignal(*iOpenSem);
			}
		else
			iClient->HbHostDown();
		}
	virtual void Reopen()
		{
		if (iOpenWaiting)
			return;
		iReopenId = TheBridge->NewId();
		TheBridge->Send(HB_OPEN, iChannel, iReopenId, 0, iService.Ptr(), iService.Length());
		}
public:
	MHbKernClient* iClient;
	TBuf8<HB_MAX_SERVICE> iService;
	DSemaphore* iOpenSem;
	TUint32 iOpenId, iReopenId;
	TInt iOpenResult;
	TBool iOpenWaiting, iOpen;
	};

// the bridge, installed here when no user client loaded hostbridge.ldd yet
DHostBridge* Bridge()
	{
	if (!TheBridge)
		{
		DHostBridge* b = new DHostBridge;
		if (!b)
			return NULL;
		TInt r = Kern::InstallLogicalDevice(b);		// runs Install(): sets TheBridge
		if (r != KErrNone && r != KErrAlreadyExists)
			Kern::Printf("SYBHB: kernel-side install failed (%d)", r);
		}
	return TheBridge && TheBridge->iLock ? TheBridge : NULL;
	}

} // namespace

EXPORT_C TInt HbKern::Open(const TDesC8& aService, MHbKernClient& aClient, TUint32& aHandle)
	{
	DHostBridge* b = Bridge();
	if (!b)
		return KErrNotReady;
	if (aService.Length() == 0 || aService.Length() > HB_MAX_SERVICE)
		return KErrArgument;
	DHbKernEndpoint* e = new DHbKernEndpoint;
	if (!e)
		return KErrNoMemory;
	e->iClient = &aClient;
	e->iService = aService;
	_LIT(KSem, "HostBridgeKOpen");
	TInt r = Kern::SemaphoreCreate(e->iOpenSem, KSem, 0);
	if (r != KErrNone)
		{
		delete e;
		return r;
		}
	Kern::MutexWait(*b->iLock);
	r = b->AddEndpoint(e);
	if (r == KErrNone)
		{
		e->iOpenId = b->NewId();
		e->iOpenResult = KErrNotReady;
		e->iOpenWaiting = ETrue;
		r = b->Send(HB_OPEN, e->iChannel, e->iOpenId, 0, e->iService.Ptr(), e->iService.Length());
		}
	Kern::MutexSignal(*b->iLock);
	if (r == KErrNone && Kern::SemaphoreWait(*e->iOpenSem, KOpenWaitTicks) != KErrNone)
		Kern::Printf("SYBHB: kernel open %S: no answer in 3 s", &e->iService);
	Kern::MutexWait(*b->iLock);
	e->iOpenWaiting = EFalse;
	r = r == KErrNone || r == KErrNotReady ? e->iOpenResult : r;
	if (r == KErrNotReady)
		r = KErrNone;					// no daemon now: kept, opened again at HOSTUP (HbOpened then)
	else
		e->iOpen = r == KErrNone;
	if (r != KErrNone)
		{
		for (TInt i = 0; i < KMaxChannels; ++i)
			if (b->iChannels[i] == e)
				b->iChannels[i] = NULL;
		}
	Kern::MutexSignal(*b->iLock);
	Kern::Printf("SYBHB: kernel open \"%S\" channel %u: %d%s", &e->iService, e->iChannel, r,
				 r == KErrNone && !e->iOpen ? " (no daemon yet)" : "");
	if (r != KErrNone)
		{
		Kern::SafeClose((DObject*&)e->iOpenSem, NULL);
		delete e;
		return r;
		}
	aHandle = (TUint32)e;
	return KErrNone;
	}

EXPORT_C TInt HbKern::Request(TUint32 aHandle, TUint32 aOp, const TUint8* aPay, TUint32 aLen, TUint32* aId)
	{
	DHbKernEndpoint* e = (DHbKernEndpoint*)aHandle;
	if (!e || !TheBridge)
		return KErrBadHandle;
	if (aLen > HB_MAX_PAYLOAD)
		return KErrTooBig;
	if (!e->iOpen)
		return KErrNotReady;
	const TUint32 id = TheBridge->NewId();
	TInt r = TheBridge->Send(HB_REQUEST, e->iChannel, id, aOp, aPay, aLen);
	if (r == KErrNone && aId)
		*aId = id;
	return r;
	}

EXPORT_C void HbKern::Cancel(TUint32 aHandle, TUint32 aId)
	{
	DHbKernEndpoint* e = (DHbKernEndpoint*)aHandle;
	if (e && TheBridge && e->iOpen)
		TheBridge->Send(HB_CANCEL, e->iChannel, aId, 0, NULL, 0);
	}

EXPORT_C void HbKern::Close(TUint32 aHandle)
	{
	DHbKernEndpoint* e = (DHbKernEndpoint*)aHandle;
	if (!e || !TheBridge)
		return;
	TheBridge->RemoveEndpoint(e);
	Kern::Printf("SYBHB: kernel close channel %u \"%S\"", e->iChannel, &e->iService);
	Kern::SafeClose((DObject*&)e->iOpenSem, NULL);
	delete e;
	}

EXPORT_C void HbKern::Lock()
	{
	if (TheBridge && TheBridge->iLock)
		Kern::MutexWait(*TheBridge->iLock);
	}

EXPORT_C void HbKern::Unlock()
	{
	if (TheBridge && TheBridge->iLock)
		Kern::MutexSignal(*TheBridge->iLock);
	}

EXPORT_C TInt HbKern::State()
	{
	return TheBridge && TheBridge->iReady && Reg(HB_R_CONNECTED) ? EHbStateConnected : 0;
	}

DECLARE_STANDARD_LDD()
	{
	return new DHostBridge;
	}
