// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// vibraadaptation.dll (ours): HWRM's vibra plug-in (ECom interface 0x10205028, default_data "HWRMVibra",
// implementation 0x10204CB4: the 808's own registration, kept) over the host bridge's `haptics` service
// (tools/hostbridge/services/haptics.py, docs/hostbridge/haptics.md). Commands 2001..2004 go to the daemon as they are;
// the answer is TPckgBuf<TInt>(the daemon's status) for every command, failures included (savibraservice left a failed
// start/stop unanswered and panicked on a failed stop: src/recovered/savibraservice/README.md).
// Contract: src/recovered/vibraadaptation/README.md "Interface our replacement must implement". Original work.
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include "hwrmbridge.h"

namespace {

const TInt KFirstCommand = 2001;		// StartVibra
const TInt KLastCommand = 2004;			// PulseVibra
_LIT8(KService, "haptics");

class CVibraBridge : public CHwrmBridgeService, public MBridgeOwner
	{
public:
	static CVibraBridge* NewL();
	~CVibraBridge() { iCore.Close(); }
	void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData);
	void CancelCommandL(TUint8 aTransId, TInt aCommandId);
	void CommandDone(CBridgeCommand* aCommand, TInt aStatus);
private:
	CVibraBridge() {}
	void RespondL(CBridgeCommand* aCommand, TInt aStatus);
private:
	TBridgeCore iCore;
	};

CVibraBridge* CVibraBridge::NewL()
	{
	CVibraBridge* self = new (ELeave) CVibraBridge;
	self->iCore.Open(KService);
	return self;
	}

void CVibraBridge::ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData)
	{
	if (aCommandId < KFirstCommand || aCommandId > KLastCommand)
		User::Leave(KErrGeneral);			// as the 808's plug-in: no such vibra command
	iCore.StartL(*this, aCommandId, aTransId, aData, 0);
	}

void CVibraBridge::CancelCommandL(TUint8 aTransId, TInt /*aCommandId*/)
	{
	iCore.Cancel(aTransId);
	}

void CVibraBridge::CommandDone(CBridgeCommand* aCommand, TInt aStatus)
	{
	iCore.Remove(aCommand);
	TRAPD(r, RespondL(aCommand, aStatus));
	if (r != KErrNone)
		RDebug::Printf("HWRMBRIDGE: vibra %d: HWRM's ProcessResponseL left %d (dropped)", aCommand->CommandId(), r);
	delete aCommand;
	}

void CVibraBridge::RespondL(CBridgeCommand* aCommand, TInt aStatus)
	{
	RDebug::Printf("HWRMBRIDGE: vibra %d tid %d -> %d", aCommand->CommandId(), aCommand->TransId(), aStatus);
	TPckgBuf<TInt> answer(aStatus);
	if (iResponseCallback)
		iResponseCallback->ProcessResponseL(aCommand->CommandId(), aCommand->TransId(), answer);
	}

TAny* NewVibraL()
	{
	return CVibraBridge::NewL();
	}

const TImplementationProxy KProxy[] = { IMPLEMENTATION_PROXY_ENTRY(0x10204CB4, NewVibraL) };

}

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aCount)
	{
	aCount = sizeof(KProxy) / sizeof(KProxy[0]);
	return KProxy;
	}
