// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// lightsadaptation.dll (ours): HWRM's light plug-in (ECom interface 0x10205028, default_data "HWRMLight",
// implementation 0x10204CB3: the 808's own registration, kept) over the host bridge's `light` service
// (tools/hostbridge/services/light.py, docs/hostbridge/light.md). Commands 1001..1007 go to the daemon as they are
// (op = command id, payload = HWRM's TPckgBuf); the answer is TPckgBuf<TInt>(the daemon's status).
// Contract: src/recovered/lightsadaptation/README.md "Interface our replacement must implement". Original work.
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include "hwrmbridge.h"

namespace {

const TInt KFirstCommand = 1001;		// LightsOn
const TInt KLastCommand = 1007;			// SetColor
_LIT8(KService, "light");

class CLightsBridge : public CHwrmBridgeService, public MBridgeOwner
	{
public:
	static CLightsBridge* NewL();
	~CLightsBridge() { iCore.Close(); }
	void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData);
	void CancelCommandL(TUint8 aTransId, TInt aCommandId);
	void CommandDone(CBridgeCommand* aCommand, TInt aStatus);
private:
	CLightsBridge() {}
	void RespondL(CBridgeCommand* aCommand, TInt aStatus);
private:
	TBridgeCore iCore;
	};

CLightsBridge* CLightsBridge::NewL()
	{
	CLightsBridge* self = new (ELeave) CLightsBridge;
	self->iCore.Open(KService);
	return self;
	}

void CLightsBridge::ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData)
	{
	if (aCommandId < KFirstCommand || aCommandId > KLastCommand)
		User::Leave(KErrGeneral);			// as the 808's plug-in: no such light command
	iCore.StartL(*this, aCommandId, aTransId, aData, 0);
	}

void CLightsBridge::CancelCommandL(TUint8 aTransId, TInt /*aCommandId*/)
	{
	iCore.Cancel(aTransId);
	}

void CLightsBridge::CommandDone(CBridgeCommand* aCommand, TInt aStatus)
	{
	iCore.Remove(aCommand);
	TRAPD(r, RespondL(aCommand, aStatus));
	if (r != KErrNone)
		RDebug::Printf("HWRMBRIDGE: light %d: HWRM's ProcessResponseL left %d (dropped)", aCommand->CommandId(), r);
	delete aCommand;
	}

void CLightsBridge::RespondL(CBridgeCommand* aCommand, TInt aStatus)
	{
	RDebug::Printf("HWRMBRIDGE: light %d tid %d -> %d", aCommand->CommandId(), aCommand->TransId(), aStatus);
	TPckgBuf<TInt> answer(aStatus);
	if (iResponseCallback)
		iResponseCallback->ProcessResponseL(aCommand->CommandId(), aCommand->TransId(), answer);
	}

TAny* NewLightsL()
	{
	return CLightsBridge::NewL();
	}

const TImplementationProxy KProxy[] = { IMPLEMENTATION_PROXY_ENTRY(0x10204CB3, NewLightsL) };

}

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aCount)
	{
	aCount = sizeof(KProxy) / sizeof(KProxy[0]);
	return KProxy;
	}
