// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// nfcdrv.ldd stand-in (Nokia 808 and other Belle NFC phones): the NFC chip's kernel driver, channel "NfcDriver",
// with a PN544 behind it (pn544.h) that is switched on and never sees a tag or a peer.
//
// Why: without the driver nfcserver.exe leaves at start (nfcdalnative.dll: User::LoadLogicalDevice("NfcDrv")
// = -1 -> "CNfcAi::NewL error -1"), and every NFC client that starts the server waits forever. Bounce Boing
// Battle (preinstalled on the 808's C:) builds an LLCP provider (llcp.dll CLlcpProvider::NewL) behind its "nfc"
// splash and never got past it (2026-11-28). The real NfcDrv.LDD drives the chip over i2c0/egpio itself (no PDD
// seam, docs/research/808-driver-seams.md), so the chip is modelled here, at the byte stream.
//
// Channel interface as nfcdalnative.dll (uid 2001e291) uses it [V Ghidra 2026-11-28]:
//   DoCreate("NfcDriver", TVersion(1,1,7011), unit = from the DAL's config)
//   DoControl 0: read 12 bytes of capabilities (TBuf8<12>); 1: write 12 bytes of configuration;
//             2: read a 0x58-byte information block (TVersion, TBuf8<32>, TVersion); 3: one argument;
//             4 and 5: two arguments; 5 = (line, &value): the chip's control lines (pn544.h)
//   DoRequest 0: read (descriptor, &length), 1: write (descriptor, &length): the chip's byte stream; the host
//             reads exactly what it asks for (the LEN byte, then the rest, as over i2c)
//             2: one argument, 3: none [I: notifications; 2 is completed when the chip has bytes, as an
//             interrupt line would]
//   DoCancel mask 1 = read, 2 = write, 4 = request 2, 8 = request 3
// Capabilities and information stay as the client zeroed them [I]. Everything is logged ("SYBNFC:").
#include <kernel/kernel.h>
#include "boardconfig.h"
#include "pn544.h"

_LIT(KNfcName, "NfcDriver");

namespace {
Pn544::SChip Chip;		// one chip per phone: it keeps its memory, registers and pipes across opens
}

class DNfcFactory : public DLogicalDevice
	{
public:
	DNfcFactory()
		{
		iVersion = TVersion(255, 255, 0xffff);
		iParseMask = KDeviceAllowUnit | KDeviceAllowInfo;
		iUnitsMask = 0xffffffffu;
		}
	virtual TInt Install()
		{
		// board config nfcdrv.off=1: no NFC chip driver, as before this stand-in (nfcserver leaves at start; NFC
		// clients such as Bounce Boing Battle's splash wait). Owner 2026-12-01: NFC off while the 808 runs translated
		// on the Pixel (its retries under load flood the log)
		if (BoardConfigInt("nfcdrv.off", 0))
			{
			Kern::Printf("SYBNFC: off by board config (nfcdrv.off)");
			return KErrNotSupported;
			}
		Kern::Printf("SYBNFC: install %S (PN544 model, no field)", &KNfcName);
		return SetName(&KNfcName);
		}
	virtual void GetCaps(TDes8&) const {}
	virtual TInt Create(DLogicalChannelBase*& aChannel);
	};

class DNfcChannel : public DLogicalChannelBase
	{
public:
	DNfcChannel() : iChip(Chip, &Kern::Printf) {}
	virtual ~DNfcChannel();
	virtual TInt DoCreate(TInt aUnit, const TDesC8*, const TVersion& aVer);
	virtual TInt Request(TInt aFn, TAny* a1, TAny* a2);
private:
	TInt Control(TInt aFn, TAny* a1, TAny* a2);
	void Write(DThread* aT, TRequestStatus* aS, TAny* aDes, TInt aLen);
	void Read(DThread* aT, TRequestStatus* aS, TAny* aDes, TInt aLen);
	void TryDeliver();
	void Complete(TInt aN, TInt aReason);
private:
	Pn544::TChip iChip;
	DMutex* iLock;
	// pending requests 0..3 (read, write, 2, 3) and their client threads
	TRequestStatus* iStatus[4];
	DThread* iThread[4];
	TAny* iRxDes;
	TInt iRxWant;
	};

DNfcChannel::~DNfcChannel()
	{
	if (iLock)
		Kern::SafeClose((DObject*&)iLock, NULL);
	}

TInt DNfcChannel::DoCreate(TInt aUnit, const TDesC8*, const TVersion& aVer)
	{
	Kern::Printf("SYBNFC: open unit %d ver %d.%d.%d by %O", aUnit, aVer.iMajor, aVer.iMinor, aVer.iBuild,
				 &Kern::CurrentThread());
	_LIT(KLock, "NfcDrvLock");
	return Kern::MutexCreate(iLock, KLock, KMutexOrdGeneral0);
	}

void DNfcChannel::Complete(TInt aN, TInt aReason)
	{
	if (iStatus[aN])
		{
		Kern::RequestComplete(iThread[aN], iStatus[aN], aReason);	// nulls iStatus[aN]
		iThread[aN] = NULL;
		}
	}

void DNfcChannel::TryDeliver()
	{
	TInt have = iChip.RxLen();
	if (iStatus[0] && have > 0 && have >= iRxWant)
		{
		TInt n = iRxWant > 0 ? iRxWant : have;
		TPtrC8 d(iChip.Rx(), n);
		TInt r = Kern::ThreadDesWrite(iThread[0], iRxDes, d, 0, KChunkShiftBy0, &Kern::CurrentThread());
		iChip.Consume(n);
		Complete(0, r);
		}
	if (iChip.RxLen() > 0)
		Complete(2, KErrNone);
	}

void DNfcChannel::Write(DThread* aT, TRequestStatus* aS, TAny* aDes, TInt aLen)
	{
	TUint8 buf[Pn544::KMaxWrite];
	TPtr8 in(buf, sizeof(buf));
	TInt r = Kern::ThreadDesRead(aT, aDes, in, 0, KChunkShiftBy0);
	if (r == KErrNone && aLen > 0 && aLen < in.Length())
		in.SetLength(aLen);
	Kern::RequestComplete(aT, aS, r);
	if (r != KErrNone)
		{
		Kern::Printf("SYBNFC: write: descriptor %08x unreadable (%d)", aDes, r);
		return;
		}
	iChip.Write(buf, in.Length());
	TryDeliver();
	}

void DNfcChannel::Read(DThread* aT, TRequestStatus* aS, TAny* aDes, TInt aLen)
	{
	if (iStatus[0])
		Kern::Printf("SYBNFC: read issued while one is pending");
	iStatus[0] = aS;
	iThread[0] = aT;
	iRxDes = aDes;
	iRxWant = aLen > 0 ? aLen : Kern::ThreadGetDesMaxLength(aT, aDes);
	TryDeliver();
	}

TInt DNfcChannel::Control(TInt aFn, TAny* a1, TAny* a2)
	{
	TUint32 v[2] = {0, 0};
	if (((TLinAddr)a2 & 3) == 0 && (TLinAddr)a2 >= 0x1000)
		Kern::ThreadRawRead(&Kern::CurrentThread(), a2, v, sizeof(v));
	Kern::Printf("SYBNFC: ctl %d a1=%08x a2=%08x *a2=%08x", aFn, a1, a2, v[0]);
	if (aFn == 5)
		iChip.SetLine((TUint)a1, v[0]);
	return KErrNone;
	}

TInt DNfcChannel::Request(TInt aFn, TAny* a1, TAny* a2)
	{
	DThread* t = &Kern::CurrentThread();
	NKern::ThreadEnterCS();
	Kern::MutexWait(*iLock);
	TInt r = KErrNone;
	if (aFn == (TInt)KMaxTInt)						// DoCancel(mask)
		{
		for (TInt i = 0; i < 4; ++i)
			if (((TUint)a1 >> i) & 1)
				Complete(i, KErrCancel);
		}
	else if (aFn < 0)								// DoRequest(n, status, a1, a2): a2 -> { a1, a2 }
		{
		TInt n = ~aFn;
		TRequestStatus* s = (TRequestStatus*)a1;
		TUint32 args[2] = {0, 0};
		if (a2)
			Kern::ThreadRawRead(t, a2, args, sizeof(args));
		TInt len = -1;									// the second argument points at a length
		if (args[1] && (args[1] & 3) == 0)
			Kern::ThreadRawRead(t, (TAny*)args[1], &len, sizeof(len));
		if (n == 1)
			Write(t, s, (TAny*)args[0], len);
		else if (n == 0)
			Read(t, s, (TAny*)args[0], len);
		else if (n == 2 || n == 3)
			{
			if (iStatus[n])
				Complete(n, KErrCancel);
			iStatus[n] = s;
			iThread[n] = t;
			TryDeliver();
			}
		else
			{
			Kern::Printf("SYBNFC: request %d unknown", n);
			Kern::RequestComplete(t, s, KErrNotSupported);
			}
		}
	else
		r = Control(aFn, a1, a2);
	Kern::MutexSignal(*iLock);
	NKern::ThreadLeaveCS();
	return r;
	}

TInt DNfcFactory::Create(DLogicalChannelBase*& aChannel)
	{
	aChannel = new DNfcChannel;
	return aChannel ? KErrNone : KErrNoMemory;
	}

DECLARE_STANDARD_LDD()
	{
	return new DNfcFactory;
	}
