// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The `bt` service's payloads (tools/hostbridge/services/bt.py, docs/hostbridge/bt.md) for our HCTL (hbhctl.cpp), in
// plain C++ with no Symbian types so that tests/hostbridge_bt_test.py compiles it for the host.
#ifndef HBBTMAP_H
#define HBBTMAP_H

namespace HbBt
{
typedef unsigned char u8;
typedef unsigned short u16;

enum
	{
	KOpOpen = 1, KOpTx = 2, KOpClose = 3, KOpInfo = 4, KOpRecv = 5,
	KNoteDown = 0x11,
	KMaxPayload = 8192,			// the host bridge's
	KH4Command = 1, KH4Acl = 2, KH4Sco = 3, KH4Event = 4
	};

// A RECV reply: u16 count, {u16 len, H4 packet} * count. The cursor hands out one packet at a time.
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

// Where a received H4 packet goes and which bytes of it, as the 808's HCTL hands them up (src/recovered/
// h4plushciv2_hctl chunk1.cpp 0x8086ed92 [verified]): the type byte dropped; an event cut to its parameter length + 2;
// ACL cut to its data length + 4; SCO whole. Anything else (or a packet shorter than its header) is dropped.
enum TSink { EDrop, EEvent, EAcl, ESco };
inline TSink Classify(const u8* aPkt, int aLen, int* aOffset, int* aLength)
	{
	*aOffset = 1;
	*aLength = 0;
	if (aLen < 1)
		return EDrop;
	int body = aLen - 1;
	switch (aPkt[0])
		{
	case KH4Event:
		if (body < 2 || aPkt[2] + 2 > body)
			return EDrop;
		*aLength = aPkt[2] + 2;
		return EEvent;
	case KH4Acl:
		{
		if (body < 4)
			return EDrop;
		int l = (aPkt[3] | (aPkt[4] << 8)) + 4;
		if (l > body)
			return EDrop;
		*aLength = l;
		return EAcl;
		}
	case KH4Sco:
		if (body < 3)
			return EDrop;
		*aLength = body;
		return ESco;
	default:
		return EDrop;
		}
	}

// What a RECV completion means for the HCTL
enum TAction { EDeliver, EIgnore, EControllerLost };
inline TAction RecvAction(int aStatus)
	{
	if (aStatus == 0)
		return EDeliver;
	if (aStatus == -3)				// KErrCancel: ours (power off)
		return EIgnore;
	return EControllerLost;			// KErrDisconnected (DOWN), KErrNotReady (daemon gone / restarted), anything else
	}
}

#endif
