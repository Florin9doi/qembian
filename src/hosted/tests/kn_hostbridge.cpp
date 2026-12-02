// kn_hostbridge: the hosted host-bridge device (src/hosted/variant/hhostbridge.cpp; protocol syborg_hostbridge.h) with
// a fake daemon in this test (a SOCK_SEQPACKET listener) and the LDD's side of the ring played here: registers, ring
// checks, answers without a daemon (KErrNotReady), framing errors both ways (version mismatch, oversize, truncated,
// length mismatch, host-only types), message order through the socket (request then cancel), RX-full queueing, and a
// daemon restart (HOSTDOWN, KErrNotReady meanwhile, reconnect, HOSTUP). docs/hosted-eka2/host-bridge.md.
#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>
extern "C" {
#include "syborg_hostbridge.h"
}

extern TInt HostedBoardInit(const char* aBoardConfig, const char* aRofsImage);
extern TInt HostedHostBridgeAttach(const char* aSocket);
extern TUint32 HostedIoRead(TUint32 aAddr);
extern void HostedIoWrite(TUint32 aAddr, TUint32 aValue);
extern TLinAddr HostedPhysicalToLinear(TPhysAddr aPhys, TUint32 aSize);
extern TBool HostedIrqRaised(TInt aIrq);
extern void HostedLowerIrq(TInt aIrq);

static const TUint32 KHb = HOSTED_IO_BASE + 0xb000;	// KHwSVPSnapDevice, as the stand-in reaches it
static const char* const KPath = "/tmp/kn_hostbridge.sock";
static const TUint32 KArea = 0x3000, KTxo = 0x1000, KRxo = 0x2000, KRing = 0x1000;

static TUint32 Rd(TInt aReg) { return HostedIoRead(KHb + (aReg << 2)); }
static void Wr(TInt aReg, TUint32 aV) { HostedIoWrite(KHb + (aReg << 2), aV); }

static TUint8* A;			// the ring area
static TPhysAddr APhys;
static TUint32 ReqId = 100;

static TUint32 G32(TUint32 aOff) { return hb_get32(A + aOff); }
static void S32(TUint32 aOff, TUint32 aV) { hb_put32(A + aOff, aV); }
static void Mem(void*, unsigned aOff, void* aBuf, unsigned aLen, int aWrite)
	{
	if (aWrite) memcpy(A + aOff, aBuf, aLen); else memcpy(aBuf, A + aOff, aLen);
	}

// the guest puts one message in the TX ring (aDeclared: the header's length, normally aLen) and rings
static void Tx(TUint32 aType, TUint32 aCh, TUint32 aId, TUint32 aOp, const void* aPay, TUint32 aLen,
			   TInt aVersion = HB_VERSION, TInt aDeclared = -1, TBool aRing = ETrue)
	{
	HbHeader h = { (unsigned short)aVersion, (unsigned short)aType, aCh, aId, aOp, 0,
	               aDeclared < 0 ? aLen : (TUint32)aDeclared };
	TUint8 m[HB_MAX_MSG + 64];
	hb_encode(m, &h);
	memcpy(m + HB_HDR, aPay, aLen);
	TUint32 n = hb_pad4(HB_HDR + aLen), head = G32(HB_RING_O_TX_HEAD);
	memset(m + HB_HDR + aLen, 0, n - HB_HDR - aLen);
	hb_ring_copy(Mem, 0, KTxo, KRing, head, m, n, 1);
	S32(HB_RING_O_TX_HEAD, head + n);
	if (aRing)
		Wr(HB_R_DOORBELL, 1);
	}

// the next message in the RX ring (waits up to aMs); its payload into aPay
static TBool Rx(HbHeader& aH, TUint8* aPay = NULL, TInt aMs = 2000)
	{
	for (TInt t = 0; t < aMs * 2; ++t)
		{
		TUint32 head = G32(HB_RING_O_RX_HEAD), tail = G32(HB_RING_O_RX_TAIL);
		if (head != tail)
			{
			TUint8 hb[HB_HDR];
			hb_ring_copy(Mem, 0, KRxo, KRing, tail, hb, HB_HDR, 0);
			hb_decode(hb, &aH);
			if (aPay)
				hb_ring_copy(Mem, 0, KRxo, KRing, tail + HB_HDR, aPay, aH.length, 0);
			S32(HB_RING_O_RX_TAIL, tail + hb_pad4(HB_HDR + aH.length));
			Wr(HB_R_DOORBELL, 1);
			return ETrue;
			}
		hsleep_us(500);
		}
	return EFalse;
	}

static TBool RxEmpty() { return G32(HB_RING_O_RX_HEAD) == G32(HB_RING_O_RX_TAIL); }

// ---- the fake daemon
struct SAddr { TUint16 iFamily; char iPath[108]; };
static TInt Listener = -1;
static void Listen()
	{
	hsys(SYS_unlinkat, -100, KPath, 0);
	Listener = hsys(SYS_socket, 1, 5 | 0x80000, 0);
	SAddr a;
	memset(&a, 0, sizeof a);
	a.iFamily = 1;
	memcpy(a.iPath, KPath, strlen(KPath));
	hsys(SYS_bind, Listener, &a, sizeof a);
	hsys(SYS_listen, Listener, 4);
	}
static TInt Accept()
	{
	TInt fd = hsys(SYS_accept4, Listener, 0, 0, 0x80000);
	htimeval tv = { 3, 0 };
	hsys(SYS_setsockopt, fd, 1, 20 /* SO_RCVTIMEO */, &tv, sizeof tv);
	return fd;
	}
static TInt PeerRecv(TInt aFd, HbHeader& aH, TUint8* aPay)
	{
	TUint8 b[HB_MAX_MSG + 4];
	TInt n = hsys(SYS_recvfrom, aFd, b, sizeof b, 0, 0, 0);
	if (n >= (TInt)HB_HDR)
		{
		hb_decode(b, &aH);
		if (aPay)
			memcpy(aPay, b + HB_HDR, n - HB_HDR);
		}
	return n;
	}
static void PeerSend(TInt aFd, TUint32 aType, TUint32 aCh, TUint32 aId, TUint32 aOp, TInt aStatus, const void* aPay,
					 TUint32 aLen, TInt aVersion = HB_VERSION, TInt aDeclared = -1)
	{
	static TUint8 b[HB_MAX_MSG + 200];
	HbHeader h = { (unsigned short)aVersion, (unsigned short)aType, aCh, aId, aOp, aStatus,
	               aDeclared < 0 ? aLen : (TUint32)aDeclared };
	hb_encode(b, &h);
	if (aLen)
		memcpy(b + HB_HDR, aPay, aLen);
	hsys(SYS_sendto, aFd, b, HB_HDR + aLen, 0x4000, 0, 0);
	}

static TBool WaitFor(TUint32 aReg, TUint32 aValue, TInt aMs)
	{
	for (TInt t = 0; t < aMs; ++t)
		{
		if (Rd(aReg) == aValue)
			return ETrue;
		hsleep_us(1000);
		}
	return EFalse;
	}

static void SetupArea(TUint32 aMagic, TUint32 aTxo, TUint32 aTxs, TUint32 aRxo, TUint32 aRxs)
	{
	memset(A, 0, KArea);
	S32(HB_RING_O_MAGIC, aMagic);
	S32(HB_RING_O_TX_OFF, aTxo); S32(HB_RING_O_TX_SIZE, aTxs);
	S32(HB_RING_O_RX_OFF, aRxo); S32(HB_RING_O_RX_SIZE, aRxs);
	Wr(HB_R_RING_BASE, APhys);
	Wr(HB_R_RING_SIZE, KArea);
	}

int main(int, char**)
	{
	HCHECK(HostedBoardInit(NULL, NULL) == KErrNone, "board");
	HCHECK(Epoc::AllocPhysicalRam(KArea, APhys, 12) == KErrNone && (A = (TUint8*)HostedPhysicalToLinear(APhys, KArea)) != 0,
	       "ring area in board RAM at %08x", APhys);
	HCHECK(HostedHostBridgeAttach(NULL) == KErrNone, "attached without a daemon");
	HCHECK(Rd(HB_R_ID) == SYBORG_ID_HOSTBRIDGE && Rd(HB_R_VERSION) == HB_VERSION && Rd(HB_R_MAX_PAYLOAD) == HB_MAX_PAYLOAD,
	       "ID %08x, VERSION 1, MAX_PAYLOAD 8192", Rd(HB_R_ID));
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_OFF && Rd(HB_R_CONNECTED) == 0, "ring off, not connected at reset");

	// ring layout checks
	SetupArea(0x12345678, KTxo, KRing, KRxo, KRing);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_BAD_MAGIC, "bad magic refused");
	SetupArea(HB_RING_MAGIC, KTxo, 0x2000, KRxo, KRing);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_BAD_LAYOUT, "overlapping rings refused (%u)", Rd(HB_R_RING_STATUS));
	SetupArea(HB_RING_MAGIC, KTxo, 0x1800, KRxo, KRing);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_BAD_LAYOUT, "a ring size that is not a power of two refused");
	SetupArea(HB_RING_MAGIC, 0x20, KRing, KRxo, KRing);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_BAD_LAYOUT, "a ring over the area header refused");
	Wr(HB_R_RING_SIZE, 0x100);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_BAD_SIZE, "a too small area refused");
	Wr(HB_R_RING_BASE, 0x10000000);
	Wr(HB_R_RING_SIZE, KArea);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_UNMAPPED, "an area outside board RAM refused");
	SetupArea(HB_RING_MAGIC, KTxo, KRing, KRxo, KRing);
	HCHECK(Rd(HB_R_RING_STATUS) == HB_RING_OK, "valid ring enabled");
	Wr(HB_R_INT_ENABLE, 1);

	// no daemon: OPEN and REQUEST answered KErrNotReady at once, CANCEL/CLOSE ignored
	HbHeader h;
	// the oversize NOTIFY below sends HB_MAX_PAYLOAD + 100 bytes from here: room for all of them. Bug 2026-12-01: 64 bytes
	// of slack, an over-read the ARM build never noticed; on arm64 the main stack ends at 4 GB and it faulted
	TUint8 pay[HB_MAX_PAYLOAD + 128];
	Tx(HB_OPEN, 1, ++ReqId, 0, "echo", 4);
	HCHECK(Rx(h) && h.type == HB_REPLY && h.channel == 1 && h.id == ReqId && h.status == HB_ERR_NOT_READY && h.length == 0,
	       "no daemon: OPEN -> REPLY KErrNotReady (type %u status %d)", h.type, h.status);
	HCHECK(HostedIrqRaised(SYBORG_HOSTBRIDGE_IRQ) && (Rd(HB_R_INT_STATUS) & HB_INT_RX), "the reply raised IRQ 17, INT_STATUS RX");
	Wr(HB_R_INT_ACK, HB_INT_RX);
	HostedLowerIrq(SYBORG_HOSTBRIDGE_IRQ);
	HCHECK(Rd(HB_R_INT_STATUS) == 0, "INT_ACK clears RX");
	Tx(HB_REQUEST, 1, ++ReqId, 7, "abc", 3);
	HCHECK(Rx(h) && h.type == HB_REPLY && h.id == ReqId && h.op == 7 && h.status == HB_ERR_NOT_READY,
	       "no daemon: REQUEST -> REPLY KErrNotReady, op echoed");
	TUint32 dropped = Rd(HB_R_DROPPED);
	Tx(HB_CANCEL, 1, ReqId, 0, "", 0);
	Tx(HB_CLOSE, 1, 0, 0, "", 0);
	HCHECK(!Rx(h, NULL, 20) && Rd(HB_R_DROPPED) == dropped, "no daemon: CANCEL and CLOSE vanish, not counted as errors");

	// framing errors from the guest
	Tx(HB_REQUEST, 1, ++ReqId, 1, "x", 1, 2);
	HCHECK(Rx(h) && h.status == HB_ERR_NOT_SUPPORTED && h.id == ReqId && Rd(HB_R_DROPPED) == dropped + 1,
	       "guest version 2: REPLY KErrNotSupported, counted (%d)", h.status);
	{
		TUint32 tail = G32(HB_RING_O_TX_TAIL);
		HbHeader big = { HB_VERSION, HB_REQUEST, 1, ++ReqId, 1, 0, HB_MAX_PAYLOAD + 4 };
		TUint8 m[HB_HDR];
		hb_encode(m, &big);
		hb_ring_copy(Mem, 0, KTxo, KRing, tail, m, HB_HDR, 1);
		// a declared length the ring cannot hold: truncated, the device skips to the head
		S32(HB_RING_O_TX_HEAD, tail + 64);
		Wr(HB_R_DOORBELL, 1);
		HCHECK(G32(HB_RING_O_TX_TAIL) == tail + 64 && Rd(HB_R_DROPPED) == dropped + 2 && !Rx(h, NULL, 20),
		       "truncated guest message (length past the head): skipped to the head, counted, no reply");
	}
	HbHeader oversize = { HB_VERSION, HB_REQUEST, 1, ++ReqId, 1, 0, 0 };
	{
		// the rules for messages that are whole in the ring (an oversize one does not fit a 4 KB test ring)
		HbHeader bad;
		int st = 0;
		bad = oversize; bad.length = HB_MAX_PAYLOAD + 4;
		HCHECK(hb_tx_action(&bad, HB_HDR + HB_MAX_PAYLOAD + 4, 1, &st) == HB_ACT_REPLY && st == HB_ERR_TOO_BIG,
		       "oversize request (whole in the ring): REPLY KErrTooBig");
		bad = oversize; bad.type = HB_OPEN; bad.length = HB_MAX_SERVICE + 1;
		HCHECK(hb_tx_action(&bad, 256, 1, &st) == HB_ACT_REPLY && st == HB_ERR_ARGUMENT, "service name over 32 bytes: KErrArgument");
		bad = oversize; bad.type = HB_NOTIFY;
		HCHECK(hb_tx_action(&bad, 64, 1, &st) == HB_ACT_DROP, "NOTIFY from the guest dropped");
		bad = oversize; bad.type = HB_CLOSE; bad.version = 9;
		HCHECK(hb_tx_action(&bad, 64, 1, &st) == HB_ACT_DROP, "a bad-version CLOSE dropped (nothing to answer)");
		bad = oversize; bad.length = 40;
		HCHECK(hb_tx_action(&bad, 32, 1, &st) == HB_ACT_CORRUPT, "length past the used bytes: corrupt");
	}

	// the daemon comes
	Listen();
	HCHECK(HostedHostBridgeAttach(KPath) == KErrNone, "re-attached with a daemon socket");
	SetupArea(HB_RING_MAGIC, KTxo, KRing, KRxo, KRing);
	Wr(HB_R_INT_ENABLE, 1);
	TInt peer = Accept();
	HCHECK(peer >= 0 && WaitFor(HB_R_CONNECTED, 1, 2000), "daemon accepted the device's connection");
	HCHECK(Rx(h) && h.type == HB_HOSTUP, "HOSTUP in the RX ring (type %u)", h.type);

	Tx(HB_OPEN, 3, ++ReqId, 0, "echo", 4);
	TInt n = PeerRecv(peer, h, pay);
	HCHECK(n == (TInt)HB_HDR + 4 && h.type == HB_OPEN && h.channel == 3 && h.id == ReqId && !memcmp(pay, "echo", 4),
	       "OPEN reached the daemon as one packet of 28 bytes, unpadded (%d)", n);
	PeerSend(peer, HB_REPLY, 3, ReqId, 0, 0, "", 0);
	HCHECK(Rx(h) && h.type == HB_REPLY && h.channel == 3 && h.id == ReqId && h.status == 0, "OPEN reply delivered");

	Tx(HB_REQUEST, 3, ++ReqId, 9, "hello", 5);
	const TUint32 cancelled = ReqId;
	Tx(HB_CANCEL, 3, cancelled, 0, "", 0);
	HCHECK(PeerRecv(peer, h, pay) == (TInt)HB_HDR + 5 && h.type == HB_REQUEST && h.op == 9 && !memcmp(pay, "hello", 5),
	       "REQUEST forwarded");
	HCHECK(PeerRecv(peer, h, NULL) == (TInt)HB_HDR && h.type == HB_CANCEL && h.id == cancelled, "then its CANCEL, in order");
	PeerSend(peer, HB_REPLY, 3, cancelled, 9, 0, "hello", 5);	// the daemon answered before it saw the cancel
	HCHECK(Rx(h, pay) && h.id == cancelled && h.length == 5 && !memcmp(pay, "hello", 5),
	       "a reply racing the cancel is still delivered (the LDD drops it)");

	// framing errors from the daemon: all dropped and counted, then a good NOTIFY
	dropped = Rd(HB_R_DROPPED);
	PeerSend(peer, HB_REPLY, 3, 1, 0, 0, "", 0, 2);					// version
	hsys(SYS_sendto, peer, "short", 5, 0x4000, 0, 0);				// truncated header
	PeerSend(peer, HB_NOTIFY, 3, 0, 1, 0, "abcd", 4, HB_VERSION, 9);	// length mismatch
	PeerSend(peer, HB_OPEN, 3, 0, 0, 0, "", 0);						// a host-only device type
	PeerSend(peer, HB_HOSTUP, 0, 0, 0, 0, "", 0);					// device-only type
	PeerSend(peer, HB_NOTIFY, 3, 0, 1, 0, pay, HB_MAX_PAYLOAD + 100);	// oversize
	PeerSend(peer, HB_NOTIFY, 3, 0, 42, 7, "tick", 4);
	HCHECK(Rx(h, pay) && h.type == HB_NOTIFY && h.op == 42 && h.status == 7 && !memcmp(pay, "tick", 4),
	       "bad daemon packets skipped; the next NOTIFY delivered");
	HCHECK(Rd(HB_R_DROPPED) == dropped + 6, "six bad daemon packets counted (%u)", Rd(HB_R_DROPPED) - dropped);

	// RX full: 12 notifications of 1 KB into a 4 KB ring arrive in order once the guest reads
	TUint8 kb[1024];
	for (TInt i = 0; i < 12; ++i)
		{
		memset(kb, i, sizeof kb);
		PeerSend(peer, HB_NOTIFY, 3, i, 100 + i, 0, kb, sizeof kb);
		}
	hsleep_us(100000);
	HCHECK(G32(HB_RING_O_RX_HEAD) - G32(HB_RING_O_RX_TAIL) <= KRing, "the RX ring holds what fits (%u bytes)",
	       G32(HB_RING_O_RX_HEAD) - G32(HB_RING_O_RX_TAIL));
	TBool inorder = ETrue;
	for (TInt i = 0; i < 12; ++i)
		if (!Rx(h, pay) || h.op != (TUint32)(100 + i) || h.length != 1024 || pay[0] != i || pay[1023] != i)
			inorder = EFalse;
	HCHECK(inorder && RxEmpty(), "all 12 delivered in order after the guest freed space (queued in the device)");

	// daemon restart: the process ends (its connection and listener close), a new one binds the same path
	hsys(SYS_close, peer);
	hsys(SYS_close, Listener);
	hsys(SYS_unlinkat, -100, KPath, 0);
	HCHECK(WaitFor(HB_R_CONNECTED, 0, 2000) && Rx(h) && h.type == HB_HOSTDOWN && h.status == HB_ERR_NOT_READY,
	       "daemon gone: CONNECTED 0, HOSTDOWN delivered");
	Tx(HB_REQUEST, 3, ++ReqId, 9, "x", 1);
	HCHECK(Rx(h) && h.id == ReqId && h.status == HB_ERR_NOT_READY, "while it is away: REQUEST -> KErrNotReady");
	Listen();
	peer = Accept();
	HCHECK(peer >= 0 && WaitFor(HB_R_CONNECTED, 1, 3000) && Rx(h) && h.type == HB_HOSTUP, "daemon back: reconnected, HOSTUP");
	Tx(HB_REQUEST, 3, ++ReqId, 9, "again", 5);
	HCHECK(PeerRecv(peer, h, pay) == (TInt)HB_HDR + 5 && h.id == ReqId, "requests flow to the new daemon");
	hsys(SYS_close, peer);
	hsys(SYS_unlinkat, -100, KPath, 0);
	return htest_done();
	}
