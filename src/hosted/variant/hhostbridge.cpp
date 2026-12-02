// Hosted EKA2: the syborg host-bridge device (QEMU: src/qemu-syborg/hw/arm/syborg_hostbridge.c; registers, ring and
// messages in syborg_hostbridge.h) on the hosted board. It forwards whole messages between the hostbridge.ldd ring
// (in board RAM, reached through HostedPhysicalToLinear) and the Unix SOCK_SEQPACKET socket HOST_BRIDGE_SOCKET where
// tools/hostbridge/hostbridged.py serves named services (docs/hosted-eka2/host-bridge.md).
//   guest -> host: the LDD's DOORBELL write (a nanothread) drains the TX ring: each message is sent (blocking, 2 s
//                  send timeout: a stuck daemon counts as gone) or answered here (no daemon: KErrNotReady; bad
//                  version, oversize: as the QEMU device).
//   host -> guest: one host thread ("h-hostbridge") connects (again every 500 ms while there is no daemon), reads
//                  packets and puts them in the RX ring, or in a 128 KB queue while the ring is full (it waits when
//                  that is full too); raises IRQ 17 per delivery. HOSTUP / HOSTDOWN on connection changes.
// The interrupt thread only reads INT_STATUS and writes INT_ACK (atomics): no lock is taken in ISR context.
// Original work for qembian.
#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>
extern "C" {
#include "syborg_hostbridge.h"
}

extern TInt HostedIoAttach(TUint32 aBase, TUint32 aSize, TUint32 (*aRead)(TAny*, TUint32),
                           void (*aWrite)(TAny*, TUint32, TUint32), TAny* aCtx);
extern TLinAddr HostedPhysicalToLinear(TPhysAddr aPhys, TUint32 aSize);
extern void HostedRaiseIrq(TInt aIrq);

enum { KAfUnix = 1, KSockSeqpacket = 5, KSockCloexec = 0x80000, KMsgTrunc = 0x20, KMsgNosignal = 0x4000,
       KSolSocket = 1, KSoSndtimeo = 21, KEagain = -11, KEintr = -4 };

static const TUint32 KHbIo = HOSTED_IO_BASE + (SYBORG_HOSTBRIDGE_PHYS - 0xC0000000u);
static const TUint32 KPendSize = 128 * 1024;

// ---- registers and ring layout
static TUint32 RingBase, RingSize, RingStatus = HB_RING_OFF, IntEnable;
static volatile TUint32 IntStatus, Dropped;
static TUint32 Txo, Txs, Rxo, Rxs;
static TUint8* Area;					// the ring area, mapped
// ---- connection
static char Path[108];
static volatile TInt Fd = -1, Connected;
static volatile TInt IoTid, IoGen;		// IoGen: bumped to make the io thread leave (re-attach in tests)
static volatile TInt TxLock, RxLock;	// spin locks (never taken in ISR context)
// ---- messages waiting for RX space: [u32 length][message, padded]
static TUint8 Pend[KPendSize];
static TUint32 PendHead, PendTail;
static volatile TInt PendSeq;			// futex: the io thread waits on it while Pend is full
static TUint8 TxBuf[HB_MAX_MSG + 4], RxBuf[HB_MAX_MSG + 4];
TUint32 HostedHostBridgeSent, HostedHostBridgeReceived;	// tests

static void Lock(volatile TInt& aL)
	{
	while (__atomic_exchange_n(&aL, 1, __ATOMIC_ACQUIRE))
		hsys(SYS_sched_yield);
	}
static void Unlock(volatile TInt& aL) { __atomic_store_n(&aL, 0, __ATOMIC_RELEASE); }

static void Mem(void*, unsigned aOff, void* aBuf, unsigned aLen, int aWrite)
	{
	if (aWrite)
		memcpy(Area + aOff, aBuf, aLen);
	else
		memcpy(aBuf, Area + aOff, aLen);
	}

static void Drop(const char* aDir, const HbHeader* aH, const char* aWhy)
	{
	__atomic_add_fetch(&Dropped, 1, __ATOMIC_SEQ_CST);
	hprintf("HOSTED: hostbridge: %s message dropped (%s): type %u channel %u id %u length %u\n", aDir, aWhy,
	        aH ? aH->type : 0, aH ? aH->channel : 0, aH ? aH->id : 0, aH ? aH->length : 0);
	}

static void RaiseRx()
	{
	__atomic_or_fetch(&IntStatus, HB_INT_RX, __ATOMIC_SEQ_CST);
	if (IntEnable & HB_INT_RX)
		HostedRaiseIrq(SYBORG_HOSTBRIDGE_IRQ);
	}

// caller holds RxLock: the queued messages into the RX ring while they fit
static TBool FlushLocked()
	{
	TBool any = EFalse;
	while (RingStatus == HB_RING_OK && PendHead != PendTail)
		{
		TUint32 len;
		memcpy(&len, Pend + (PendTail % KPendSize), 4);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		TUint32 head = hb_area32(Mem, 0, HB_RING_O_RX_HEAD), tail = hb_area32(Mem, 0, HB_RING_O_RX_TAIL);
		TUint32 used = head - tail, need = hb_pad4(len);
		if (used > Rxs)
			{
			hprintf("HOSTED: hostbridge: RX ring corrupt (head %u tail %u): disabled\n", head, tail);
			RingStatus = HB_RING_CORRUPT;
			break;
			}
		if (need > Rxs - used)
			break;
		TUint8 m[HB_MAX_MSG + 4];
		for (TUint32 i = 0; i < need; ++i)
			m[i] = Pend[(PendTail + 4 + i) % KPendSize];
		hb_ring_copy(Mem, 0, Rxo, Rxs, head, m, need, 1);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		hb_set_area32(Mem, 0, HB_RING_O_RX_HEAD, head + need);
		PendTail += 4 + need;
		any = ETrue;
		}
	return any;
	}

// a message for the guest; EFalse = no room in the queue (the caller may wait and retry)
static TBool Deliver(const TUint8* aMsg, TUint32 aLen)
	{
	Lock(RxLock);
	if (RingStatus != HB_RING_OK)
		{
		Unlock(RxLock);
		return ETrue;				// no ring: nothing to tell
		}
	const TUint32 need = 4 + hb_pad4(aLen);
	if (KPendSize - (PendHead - PendTail) < need)
		{
		TBool any = FlushLocked();
		Unlock(RxLock);
		if (any)
			RaiseRx();
		return EFalse;
		}
	for (TUint32 i = 0; i < 4; ++i)
		Pend[(PendHead + i) % KPendSize] = (TUint8)(aLen >> (8 * i));
	for (TUint32 i = 0; i < hb_pad4(aLen); ++i)
		Pend[(PendHead + 4 + i) % KPendSize] = i < aLen ? aMsg[i] : 0;
	PendHead += need;
	TBool any = FlushLocked();
	Unlock(RxLock);
	if (any)
		RaiseRx();
	return ETrue;
	}

static void DeliverHdr(TUint32 aType, TUint32 aChannel, TUint32 aId, TUint32 aOp, TInt aStatus)
	{
	HbHeader h = { HB_VERSION, (unsigned short)aType, aChannel, aId, aOp, aStatus, 0 };
	TUint8 m[HB_HDR];
	hb_encode(m, &h);
	if (!Deliver(m, HB_HDR))
		Drop("device", &h, "RX queue full");
	}

// the guest's TX ring: to the socket, or answered here (DOORBELL, a nanothread)
static void DrainTx()
	{
	Lock(TxLock);
	while (RingStatus == HB_RING_OK)
		{
		TUint32 head = hb_area32(Mem, 0, HB_RING_O_TX_HEAD), tail = hb_area32(Mem, 0, HB_RING_O_TX_TAIL);
		TUint32 used = head - tail;
		if (!used)
			break;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		HbHeader h;
		memset(&h, 0, sizeof h);
		int status = 0, act = HB_ACT_CORRUPT;
		if (used <= Txs && !(used & 3) && used >= HB_HDR)
			{
			TUint8 hb[HB_HDR];
			hb_ring_copy(Mem, 0, Txo, Txs, tail, hb, HB_HDR, 0);
			hb_decode(hb, &h);
			act = hb_tx_action(&h, used, Connected, &status);
			}
		if (act == HB_ACT_CORRUPT)
			{
			Drop("guest", &h, "truncated or corrupt TX ring: skipped to its head");
			hb_set_area32(Mem, 0, HB_RING_O_TX_TAIL, head);
			break;
			}
		const TUint32 len = HB_HDR + h.length;
		if (act == HB_ACT_SEND)
			{
			hb_ring_copy(Mem, 0, Txo, Txs, tail, TxBuf, len, 0);
			TInt n = hsys(SYS_sendto, Fd, TxBuf, len, KMsgNosignal, 0, 0);
			if (n != (TInt)len)
				{
				hprintf("HOSTED: hostbridge: send failed (%d): daemon treated as gone\n", n);
				Connected = 0;
				hsys(SYS_shutdown, Fd, 2);	// the io thread sees it, closes and tells HOSTDOWN
				continue;					// this message again: answered "not ready"
				}
			++HostedHostBridgeSent;
			}
		else if (act == HB_ACT_REPLY)
			{
			if (status != HB_ERR_NOT_READY)
				Drop("guest", &h, status == HB_ERR_NOT_SUPPORTED ? "version mismatch" : "oversize or bad open");
			DeliverHdr(HB_REPLY, h.channel, h.id, h.op, status);
			}
		else if (status != HB_ERR_NOT_READY)
			Drop("guest", &h, "type or format not allowed");
		hb_set_area32(Mem, 0, HB_RING_O_TX_TAIL, tail + hb_pad4(len));
		}
	Unlock(TxLock);
	}

static void Doorbell()
	{
	DrainTx();
	Lock(RxLock);
	TBool any = FlushLocked();
	Unlock(RxLock);
	if (any)
		RaiseRx();
	__atomic_add_fetch(&PendSeq, 1, __ATOMIC_SEQ_CST);
	hpfutex_wake(&PendSeq, 1);
	}

static void Enable()
	{
	Lock(TxLock);
	Lock(RxLock);
	PendHead = PendTail = 0;
	__atomic_store_n(&IntStatus, 0, __ATOMIC_SEQ_CST);
	Area = NULL;
	if (!RingSize)
		RingStatus = HB_RING_OFF;
	else if (RingSize < HB_RING_HDR + 8192 || (RingBase & 3))
		RingStatus = HB_RING_BAD_SIZE;
	else if (!(Area = (TUint8*)HostedPhysicalToLinear(RingBase, RingSize)))
		RingStatus = HB_RING_UNMAPPED;
	else
		{
		Txo = hb_area32(Mem, 0, HB_RING_O_TX_OFF);
		Txs = hb_area32(Mem, 0, HB_RING_O_TX_SIZE);
		Rxo = hb_area32(Mem, 0, HB_RING_O_RX_OFF);
		Rxs = hb_area32(Mem, 0, HB_RING_O_RX_SIZE);
		RingStatus = hb_ring_check(RingSize, hb_area32(Mem, 0, HB_RING_O_MAGIC), Txo, Txs, Rxo, Rxs);
		}
	Unlock(RxLock);
	Unlock(TxLock);
	if (RingSize)
		hprintf("HOSTED: hostbridge: ring %08x+%x: %s (status %u)\n", RingBase, RingSize,
		        RingStatus == HB_RING_OK ? "enabled" : "refused", RingStatus);
	if (RingStatus == HB_RING_OK)
		DrainTx();
	}

static TUint32 HbRead(TAny*, TUint32 aOff)
	{
	switch (aOff >> 2)
		{
	case HB_R_ID: return SYBORG_ID_HOSTBRIDGE;
	case HB_R_VERSION: return HB_VERSION;
	case HB_R_RING_BASE: return RingBase;
	case HB_R_RING_SIZE: return RingSize;
	case HB_R_INT_STATUS: return __atomic_load_n(&IntStatus, __ATOMIC_SEQ_CST);
	case HB_R_INT_ENABLE: return IntEnable;
	case HB_R_CONNECTED: return Connected;
	case HB_R_MAX_PAYLOAD: return HB_MAX_PAYLOAD;
	case HB_R_DROPPED: return Dropped;
	case HB_R_RING_STATUS: return RingStatus;
	default: return 0;
		}
	}

static void HbWrite(TAny*, TUint32 aOff, TUint32 aValue)
	{
	switch (aOff >> 2)
		{
	case HB_R_RING_BASE: RingBase = aValue; break;
	case HB_R_RING_SIZE: RingSize = aValue; Enable(); break;
	case HB_R_DOORBELL: Doorbell(); break;
	case HB_R_INT_ACK: __atomic_and_fetch(&IntStatus, ~aValue, __ATOMIC_SEQ_CST); break;
	case HB_R_INT_ENABLE:
		IntEnable = aValue & HB_INT_RX;
		if (IntEnable && (IntStatus & HB_INT_RX))
			HostedRaiseIrq(SYBORG_HOSTBRIDGE_IRQ);
		break;
	default: break;
		}
	}

static TInt TryConnect()
	{
	TInt fd = hsys(SYS_socket, KAfUnix, KSockSeqpacket | KSockCloexec, 0);
	if (fd < 0)
		return fd;
	struct { TUint16 iFamily; char iPath[108]; } a;
	memset(&a, 0, sizeof a);
	a.iFamily = KAfUnix;
	memcpy(a.iPath, Path, strlen(Path));
	TInt r = hsys(SYS_connect, fd, &a, sizeof a);
	if (r < 0)
		{
		hsys(SYS_close, fd);
		return r;
		}
	htimeval tv = { 2, 0 };
	hsys(SYS_setsockopt, fd, KSolSocket, KSoSndtimeo, &tv, sizeof tv);
	return fd;
	}

static TInt IoThread(TAny* aGen)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-hostbridge");
	const TInt gen = (TInt)aGen;
	TBool told = EFalse;
	while (gen == IoGen)
		{
		TInt fd = TryConnect();
		if (fd < 0)
			{
			if (!told)
				hprintf("HOSTED: hostbridge: no daemon at %s yet (%d; retrying every 500 ms)\n", Path, fd);
			told = ETrue;
			hsleep_us(500000);
			continue;
			}
		told = EFalse;
		Lock(TxLock);
		if (gen != IoGen)
			{
			Unlock(TxLock);
			hsys(SYS_close, fd);
			break;
			}
		Fd = fd;
		Connected = 1;
		Unlock(TxLock);
		hprintf("HOSTED: hostbridge: daemon connected at %s\n", Path);
		DeliverHdr(HB_HOSTUP, 0, 0, 0, 0);
		Doorbell();						// anything the guest queued meanwhile
		for (;;)
			{
			TInt n = hsys(SYS_recvfrom, fd, RxBuf, HB_MAX_MSG + 1, KMsgTrunc, 0, 0);
			if (n == KEintr || n == KEagain)
				continue;
			if (n <= 0 || gen != IoGen)
				break;
			const char* why = hb_rx_reject(RxBuf, n > (TInt)HB_MAX_MSG ? HB_MAX_MSG : n, n > (TInt)HB_MAX_MSG);
			HbHeader h;
			hb_decode(RxBuf, &h);
			if (why)
				{
				Drop("host", n >= (TInt)HB_HDR ? &h : NULL, why);
				continue;
				}
			++HostedHostBridgeReceived;
			while (!Deliver(RxBuf, n))
				{
				TInt seq = __atomic_load_n(&PendSeq, __ATOMIC_SEQ_CST);
				hpfutex_wait_us(&PendSeq, seq, 100000);	// the guest frees RX space and rings
				}
			}
		Lock(TxLock);
		if (Fd == fd)
			{
			Connected = 0;
			Fd = -1;
			}
		Unlock(TxLock);
		hsys(SYS_close, fd);
		hprintf("HOSTED: hostbridge: daemon gone\n");
		DeliverHdr(HB_HOSTDOWN, 0, 0, 0, HB_ERR_NOT_READY);
		}
	return 0;
	}

// aSocket: the daemon's socket; NULL = HOST_BRIDGE_SOCKET (absent: no daemon, everything answered KErrNotReady).
// Attaching again (tests) resets the registers and points the io thread at the new path.
TInt HostedHostBridgeAttach(const char* aSocket)
	{
	static TBool attached;
	const char* p = aSocket ? aSocket : hgetenv("HOST_BRIDGE_SOCKET");
	__atomic_add_fetch(&IoGen, 1, __ATOMIC_SEQ_CST);	// a running io thread leaves at its next step
	if (Fd >= 0)
		hsys(SYS_shutdown, Fd, 2);
	RingBase = RingSize = IntEnable = 0;
	Dropped = 0;
	Enable();
	Path[0] = 0;
	if (p && p[0])
		{
		if (strlen(p) >= sizeof Path)
			{
			hprintf("HOSTED: hostbridge: socket path too long: %s\n", p);
			return KErrArgument;
			}
		memcpy(Path, p, strlen(p) + 1);
		TAny* stack = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (HMAP_FAILED(stack) || hthread(&IoThread, (TAny*)IoGen, stack, 0x10000, &IoTid) < 0)
			return KErrNoMemory;
		hprintf("HOSTED: hostbridge: daemon socket %s\n", Path);
		}
	else
		hprintf("HOSTED: hostbridge: no HOST_BRIDGE_SOCKET: every open and request is answered KErrNotReady\n");
	if (attached)
		return KErrNone;
	attached = ETrue;
	return HostedIoAttach(KHbIo, SYBORG_HOSTBRIDGE_SIZE, &HbRead, &HbWrite, NULL);
	}
