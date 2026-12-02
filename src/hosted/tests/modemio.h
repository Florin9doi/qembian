// The fake modem's register window as the ISC stand-ins (iscpeer.inl) drive it, for the packet-data tests
// (kn_modemnet, kn_modemtun): send/receive frames, open a data context (PN_PIPE PIPE_CREATE + GPDS CONTEXT_ACTIVATE),
// make IPv4/UDP datagrams. Original work for qembian.
#pragma once
#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>

extern TInt HostedBoardInit(const char* aBoardConfig, const char* aRofsImage);
extern TInt HostedModemAttach(const char* aConfig, const char* aReplies);
extern TInt HostedModemNetAttach(TInt aFd);
extern void HostedModemNetStats(TUint32* aOut);
extern TBool HostedModemNetHeld();
extern TUint32 HostedIoRead(TUint32 aAddr);
extern void HostedIoWrite(TUint32 aAddr, TUint32 aValue);

enum { ENetTx, ENetTxDropped, ENetRx, ENetRxDropped, ENetRxHeld, ENetStats };	// as hmodem.cpp
static const TUint32 KModemBase = HOSTED_IO_BASE + 0x19 * 0x1000;		// port 0
enum { KTxChannel = 0x04, KTxLen = 0x08, KTxGo = 0x0C, KRxCount = 0x10, KRxChannel = 0x14, KRxLen = 0x18,
	KRxKind = 0x1C, KRxPop = 0x20, KIntEnable = 0x24, KTxBuf = 0x1000, KRxBuf = 0x1800 };
enum { TX_SEND = 1, TX_OPEN = 3, TX_DATA = 5, RX_DELIVER = 1, RX_LOG = 2, RX_DATA = 3 };

static inline TUint32 Rd(TUint32 aOff) { return HostedIoRead(KModemBase + aOff); }
static inline void Wr(TUint32 aOff, TUint32 aV) { HostedIoWrite(KModemBase + aOff, aV); }

static inline void Send(TUint32 aChannel, TUint32 aKind, const TUint8* aData, TInt aLen)
	{
	for (TInt i = 0; i < aLen; i += 4)
		{
		TUint32 w = 0;
		for (TInt k = 0; k < 4 && i + k < aLen; ++k)
			w |= (TUint32)aData[i + k] << (8 * k);
		Wr(KTxBuf + i, w);
		}
	Wr(KTxChannel, aChannel);
	Wr(KTxLen, aLen);
	Wr(KTxGo, aKind);
	}

static inline TInt Frame(TUint8* aOut, TUint32& aKind, TUint32& aChannel)
	{
	if (!Rd(KRxCount))
		return -1;
	aKind = Rd(KRxKind);
	aChannel = Rd(KRxChannel);
	TInt len = Rd(KRxLen);
	for (TInt i = 0; i < len; i += 4)
		{
		TUint32 w = Rd(KRxBuf + i);
		for (TInt k = 0; k < 4 && i + k < len; ++k)
			aOut[i + k] = (TUint8)(w >> (8 * k));
		}
	Wr(KRxPop, 1);
	return len;
	}

// the next RX_DATA frame (log and control frames skipped), waiting up to aMs for the reader thread
static inline TInt DataFrame(TUint8* aOut, TUint32& aChannel, TInt aMs)
	{
	for (TInt t = 0; t <= aMs; )
		{
		TUint32 kind;
		TInt n = Frame(aOut, kind, aChannel);
		if (n >= 0 && kind == RX_DATA)
			return n;
		if (n < 0)
			{
			hsleep_us(1000);
			++t;
			}
		}
	return -1;
	}

static inline void Drain()
	{
	TUint8 m[2048];
	TUint32 k, c;
	while (Frame(m, k, c) >= 0)
		;
	}

// data channel aData (DATAPORT, pep1 of the pipe) and control channel aCtl opened, pipe created, context 1 active;
// the frames it produced are left queued (the caller reads or drains them)
static inline void ActivateContext(TUint32 aData, TUint32 aCtl)
	{
	Send(aData, TX_OPEN, NULL, 0);
	Send(aCtl, TX_OPEN, NULL, 0);
	// PIPE_CREATE {state_after 0, prio 0, pep1 6C/<data channel> type 4, fill, pep2 00/2F type 4, fill}
	const TUint8 pipe[20] = { 0, 0, 0, 0xd9, 14, 0, 0, 0, 0x11, 0x00, 0x00, 0x00, 0x6c, (TUint8)(aData & 0xff), 0x04,
	                          0x00, 0x00, 0x2f, 0x04, 0x00 };
	Send(aCtl, TX_SEND, pipe, sizeof pipe);
	// CONTEXT_ACTIVATE {cid 1}: the newest pipe with a guest PEP carries the data
	const TUint8 act[12] = { 0, 0, 0, 0x31, 6, 0, 0, 0, 0x12, 0x08, 0x01, 0x00 };
	Send(aCtl, TX_SEND, act, sizeof act);
	}

static inline TUint16 IpSum(const TUint8* aP, TInt aLen)
	{
	TUint32 s = 0;
	for (TInt i = 0; i + 1 < aLen; i += 2)
		s += aP[i] << 8 | aP[i + 1];
	if (aLen & 1)
		s += aP[aLen - 1] << 8;
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (TUint16)~s;
	}

// an IPv4/UDP datagram of aLen bytes (UDP checksum 0 = none), the payload starting with the sequence number aSeq;
// aToPhone: 10.0.2.2:aPort -> 10.0.2.15:5000, else 10.0.2.15:5000 -> 10.0.2.2:aPort. IP header checksum valid.
static inline TInt Udp(TUint8* aOut, TInt aLen, TUint32 aSeq, TBool aToPhone, TUint16 aPort = 53)
	{
	memset(aOut, 0, aLen);
	aOut[0] = 0x45; aOut[2] = aLen >> 8; aOut[3] = aLen & 0xff; aOut[8] = 64; aOut[9] = 17;
	const TUint8 phone[4] = { 10, 0, 2, 15 }, host[4] = { 10, 0, 2, 2 };
	memcpy(aOut + 12, aToPhone ? host : phone, 4);
	memcpy(aOut + 16, aToPhone ? phone : host, 4);
	TUint16 src = aToPhone ? aPort : 5000, dst = aToPhone ? 5000 : aPort;
	aOut[20] = src >> 8; aOut[21] = src & 0xff; aOut[22] = dst >> 8; aOut[23] = dst & 0xff;
	aOut[24] = (aLen - 20) >> 8; aOut[25] = (aLen - 20) & 0xff;
	for (TInt i = 0; i < 4; ++i)
		aOut[28 + i] = (TUint8)(aSeq >> (24 - 8 * i));
	TUint16 c = IpSum(aOut, 20);
	aOut[10] = c >> 8; aOut[11] = c & 0xff;
	return aLen;
	}

static inline TUint32 NetStat(TInt aWhich)
	{
	TUint32 s[ENetStats];
	HostedModemNetStats(s);
	return s[aWhich];
	}

static inline TBool WaitFor(TBool (*aCond)(), TInt aMs)
	{
	for (TInt t = 0; t <= aMs; ++t)
		{
		if (aCond())
			return ETrue;
		hsleep_us(1000);
		}
	return EFalse;
	}
