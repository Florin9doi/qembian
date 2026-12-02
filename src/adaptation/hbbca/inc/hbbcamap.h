// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The `net` service's payloads (tools/hostbridge/services/net.py, docs/hostbridge/net.md "(a) as built") for our BCA
// (hbbca.cpp), in plain C++ with no Symbian types so that tests/hostbridge_test.py compiles it for the host.
#ifndef HBBCAMAP_H
#define HBBCAMAP_H

namespace HbBca
{
typedef unsigned char u8;
typedef unsigned short u16;

enum
	{
	KOpOpen = 1, KOpTx = 2, KOpClose = 3, KOpConfig = 4, KOpRecv = 5,
	KNoteDown = 0x11,
	KMtu = 1500,
	KMaxPayload = 8192,			// the host bridge's
	KMaxChannelName = 64		// bytes of the channel id sent with OPEN (logging only)
	};

// OPEN's payload: u16 length + the channel id as bytes (UTF-16 code units cut to 8 bits: ids are ASCII, Int_47);
// returns the payload length
inline int PackOpen(u8* aOut, const u16* aName, int aLen)
	{
	if (aLen > KMaxChannelName)
		aLen = KMaxChannelName;
	aOut[0] = (u8)aLen;
	aOut[1] = 0;
	for (int i = 0; i < aLen; ++i)
		aOut[2 + i] = aName[i] < 0x80 ? (u8)aName[i] : (u8)'?';
	return 2 + aLen;
	}

// OPEN's reply: u16 mtu; anything shorter or out of range: KMtu
inline int OpenMtu(const u8* aP, int aLen)
	{
	if (aLen < 2)
		return KMtu;
	int m = aP[0] | (aP[1] << 8);
	return m >= 576 && m <= KMaxPayload ? m : KMtu;
	}

// A RECV reply: u16 count, {u16 len, datagram} * count. The cursor hands out one packet at a time.
struct TBatch
	{
	const u8* iP;
	int iLen;
	int iPos;
	int iLeft;
	};

// > 0: packets in the batch; 0: empty; -1: malformed (shorter than its count says, or bytes left over)
inline int BatchStart(TBatch& aB, const u8* aP, int aLen)
	{
	aB.iP = aP; aB.iLen = aLen; aB.iPos = 2; aB.iLeft = 0;
	if (aLen < 2)
		return -1;
	int n = aP[0] | (aP[1] << 8);
	int pos = 2;
	for (int i = 0; i < n; ++i)
		{
		if (pos + 2 > aLen)
			return -1;
		int l = aP[pos] | (aP[pos + 1] << 8);
		pos += 2 + l;
		if (pos > aLen)
			return -1;
		}
	if (pos != aLen)
		return -1;
	aB.iLeft = n;
	return n;
	}

// the next packet: its length (0 allowed) with *aPkt set, or -1 when the batch is used up
inline int BatchNext(TBatch& aB, const u8** aPkt)
	{
	if (aB.iLeft <= 0)
		return -1;
	int l = aB.iP[aB.iPos] | (aB.iP[aB.iPos + 1] << 8);
	*aPkt = aB.iP + aB.iPos + 2;
	aB.iPos += 2 + l;
	--aB.iLeft;
	return l;
	}

// What a RECV/TX completion means for the BCA
enum TAction { EDeliver, EReopen, EDown, EIgnore };
inline TAction RecvAction(int aStatus)
	{
	if (aStatus == 0)
		return EDeliver;
	if (aStatus == -3)				// KErrCancel: ours (Close/Shutdown)
		return EIgnore;
	if (aStatus == -36)				// KErrDisconnected: the Linux side went (DOWN)
		return EDown;
	return EReopen;					// KErrNotReady (no daemon / a restarted one), KErrBadHandle, anything else: retry
	}
}

#endif
