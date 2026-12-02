// senstest: the 808's sensor channels through the real client API (sensrvclient: CSensrvChannelFinder, CSensrvChannel),
// i.e. through sensorserver.exe and the SSYs it loads (ours: src/adaptation/hbsensors, H-sensors-hostbridge). For each
// channel type given (hex) or the default list: find, open, read property DataRate / Availability, listen SECONDS and
// print every item. Drive the values from the host with `sydb sensors set ...` meanwhile.
//   sydb run 'C:\sys\bin\senstest.exe' [SECONDS] [TYPE ...]      output: serial log lines "SENSTEST: ..."
#include <e32base.h>
#include <e32debug.h>
#include <e32cons.h>
#include <sensrvchannelfinder.h>
#include <sensrvchannel.h>
#include <sensrvchannelinfo.h>
#include <sensrvdatalistener.h>
#include <sensrvgeneralproperties.h>

class CStop : public CTimer
	{
public:
	CStop() : CTimer(0) { CActiveScheduler::Add(this); }
	void Go(TInt aUs) { ConstructL(); After(aUs); }
	void RunL() { CActiveScheduler::Stop(); }
	};

class TListener : public MSensrvDataListener
	{
public:
	TListener() : iN(0), iErr(0), iCalls(0) {}
	void DataReceived(CSensrvChannel& aCh, TInt aCount, TInt aLost)
		{
		if (iCalls++ < 3)
			RDebug::Printf("SENSTEST: %08x DataReceived count %d lost %d", aCh.GetChannelInfo().iChannelType, aCount, aLost);
		for (TInt i = 0; i < aCount; i++)
			{
			TUint8 raw[64];				// GetData wants a descriptor of exactly the item size, length included (else KErrOverflow)
			TInt size = aCh.GetChannelInfo().iDataItemSize;
			if (size <= 0 || size > 64)
				size = 16;
			TPtr8 d(raw, size, size);			// as a TPckg: length = max length = the item size
			TInt r = aCh.GetData(d);
			if (r != KErrNone)
				{
				RDebug::Printf("SENSTEST: %08x %d item(s), GetData %d", aCh.GetChannelInfo().iChannelType, aCount, r);
				break;
				}
			iN++;
			const TInt32* w = (const TInt32*)d.Ptr();
			TInt n = d.Length() / 4;
			if (iN <= 5 || iN % 25 == 0)
				RDebug::Printf("SENSTEST: %08x item %d (lost %d, %d bytes): %d %d %d %d", aCh.GetChannelInfo().iChannelType,
							   iN, aLost, d.Length(), n > 2 ? w[2] : 0, n > 3 ? w[3] : 0, n > 4 ? w[4] : 0,
							   n > 5 ? w[5] : 0);
			}
		}
	void DataError(CSensrvChannel&, TSensrvErrorSeverity aE) { iErr = aE; RDebug::Printf("SENSTEST: data error %d", aE); }
	void GetDataListenerInterfaceL(TUid, TAny*& aI) { aI = NULL; }
	TInt iN, iErr, iCalls;
	};

static void OneL(TUint32 aType, TInt aSeconds)
	{
	CSensrvChannelFinder* f = CSensrvChannelFinder::NewLC();
	RSensrvChannelInfoList list;
	CleanupClosePushL(list);
	TSensrvChannelInfo q;
	q.iChannelType = aType;
	f->FindChannelsL(list, q);
	RDebug::Printf("SENSTEST: %08x: %d channel(s)", aType, list.Count());
	if (list.Count())
		{
		CSensrvChannel* ch = CSensrvChannel::NewLC(list[0]);
		TRAPD(r, ch->OpenChannelL());
		RDebug::Printf("SENSTEST: %08x open %d (item %d bytes)", aType, r, list[0].iDataItemSize);
		if (!r)
			{
			TSensrvProperty p;
			TInt v = -1;
			TRAP(r, ch->GetPropertyL(KSensrvPropIdAvailability, KSensrvItemIndexNone, p));
			if (!r) p.GetValue(v);
			RDebug::Printf("SENSTEST: %08x availability %d (%d)", aType, v, r);
			RSensrvPropertyList all;
			TRAP(r, ch->GetAllPropertiesL(all));
			RDebug::Printf("SENSTEST: %08x %d properties (%d)", aType, all.Count(), r);
			all.Close();
			TListener l;
			TRAP(r, ch->StartDataListeningL(&l, 1, 1, 0));
			RDebug::Printf("SENSTEST: %08x listening %d", aType, r);
			CStop* s = new (ELeave) CStop;
			s->Go(aSeconds * 1000000);
			CActiveScheduler::Start();
			delete s;
			RDebug::Printf("SENSTEST: %08x %d items in %d s, error %d", aType, l.iN, aSeconds, l.iErr);
			ch->StopDataListening();
			ch->CloseChannel();
			}
		CleanupStack::PopAndDestroy(ch);
		}
	CleanupStack::PopAndDestroy(2, f);
	}

static void MainL()
	{
	TBuf<128> cmd;
	User::CommandLine(cmd);
	TLex lex(cmd);
	TInt secs = 5;
	TPtrC t = lex.NextToken();
	if (t.Length())
		TLex(t).Val(secs);
	TInt any = 0;
	for (t.Set(lex.NextToken()); t.Length(); t.Set(lex.NextToken()))
		{
		TUint32 type = 0;
		if (TLex(t).Val(type, EHex) == KErrNone)
			{
			TRAPD(r, OneL(type, secs));
			RDebug::Printf("SENSTEST: %08x done %d", type, r);
			any++;
			}
		}
	if (!any)
		{
		const TUint32 KTypes[] = { 0x2000E585, 0x2000BF16, 0x2000BEE0, 0x1020507E, 0x10205088 };
		for (TUint i = 0; i < sizeof(KTypes) / sizeof(KTypes[0]); i++)
			{
			TRAPD(r, OneL(KTypes[i], secs));
			RDebug::Printf("SENSTEST: %08x done %d", KTypes[i], r);
			}
		}
	RDebug::Printf("SENSTEST: finished");
	}

GLDEF_C TInt E32Main()
	{
	CTrapCleanup* cleanup = CTrapCleanup::New();
	CActiveScheduler* sch = new CActiveScheduler;
	CActiveScheduler::Install(sch);
	TRAPD(r, MainL());
	if (r)
		RDebug::Printf("SENSTEST: left %d", r);
	delete sch;
	delete cleanup;
	return 0;
	}
