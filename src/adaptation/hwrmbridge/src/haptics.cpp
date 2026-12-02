// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hapticsadaptation.dll (ours): the haptics server's plug-in (ECom interface 0x2001CBE4, implementation 0x2001CB6E:
// the 808's own registration, kept) over the host bridge's `haptics` service (tools/hostbridge/services/haptics.py,
// docs/hostbridge/haptics.md). Every request is command 3001 carrying one vibe packet from the packetizer plug-in; it
// goes to the daemon as it is (op 3001), and the daemon's reply payload is the reply packet the packetizer decodes.
// The answer to the server is the response record {Int32 1, Int32 error, Int32 length, the packet as a stream
// descriptor}, at most 128 bytes. Never "OK" without a decodable packet: the packetizer leaves on one (empty, no
// opcode) and the client waits forever (docs/research/haptics-isi-808.md 3.3), so an OK with a packet shorter than
// {u16 opcode, s8 status} goes up as KErrGeneral.
// Contract: src/recovered/hapticsadaptation/README.md "Interface our replacement must implement". Original work.
#include <e32debug.h>
#include <s32mem.h>
#include <ecom/implementationproxy.h>
#include "hwrmbridge.h"

namespace {

const TInt KHapticsCommand = 3001;
const TInt KResponseMax = 128;				// the server's response buffer
const TInt KReplyPacketMax = KResponseMax - 16;	// 3 x Int32 + a stream descriptor header of up to 2 bytes
const TInt KReplyPacketMin = 3;				// u16 opcode + s8 status
_LIT8(KService, "haptics");

class CHapticsBridge : public CHwrmBridgeHapticsService, public MBridgeOwner
	{
public:
	static CHapticsBridge* NewL(TAny* aCallback);
	~CHapticsBridge() { iCore.Close(); }
	void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData);
	void CancelCommandL(TUint8 aTransId, TInt aCommandId);
	void CommandDone(CBridgeCommand* aCommand, TInt aStatus);
private:
	CHapticsBridge() {}
	void RespondL(CBridgeCommand* aCommand, TInt aStatus);
private:
	TBridgeCore iCore;
	};

CHapticsBridge* CHapticsBridge::NewL(TAny* aCallback)
	{
	CHapticsBridge* self = new (ELeave) CHapticsBridge;
	self->iResponseCallback = static_cast<MHwrmBridgeHapticsCallback*>(aCallback);	// the init parameter
	self->iCore.Open(KService);
	// the server refuses actuators not reported enabled; the 808's plug-in reports both at once, so do we
	if (self->iResponseCallback)
		{
		self->iResponseCallback->PluginEnabled(KHwrmActuatorAny, ETrue);
		self->iResponseCallback->PluginEnabled(KHwrmActuatorDevice, ETrue);
		}
	return self;
	}

void CHapticsBridge::ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData)
	{
	if (aCommandId != KHapticsCommand)
		User::Leave(KErrNotSupported);		// as the 808's plug-in
	iCore.StartL(*this, aCommandId, aTransId, aData, KReplyPacketMax);
	}

void CHapticsBridge::CancelCommandL(TUint8 aTransId, TInt /*aCommandId*/)
	{
	iCore.Cancel(aTransId);
	}

void CHapticsBridge::CommandDone(CBridgeCommand* aCommand, TInt aStatus)
	{
	iCore.Remove(aCommand);
	TRAPD(r, RespondL(aCommand, aStatus));
	if (r != KErrNone)
		RDebug::Printf("HWRMBRIDGE: haptics: the server's ProcessResponseL left %d (dropped)", r);
	delete aCommand;
	}

void CHapticsBridge::RespondL(CBridgeCommand* aCommand, TInt aStatus)
	{
	TPtrC8 packet(aCommand->Reply());
	if (aStatus == KErrNone && packet.Length() < KReplyPacketMin)
		aStatus = KErrGeneral;				// nothing the packetizer could decode
	if (aStatus != KErrNone)
		packet.Set(KNullDesC8);
	RDebug::Printf("HWRMBRIDGE: haptics tid %d -> %d (reply %d bytes, op %02x)", aCommand->TransId(), aStatus,
				   packet.Length(), packet.Length() ? packet[0] : 0);
	TBuf8<KResponseMax> record;
	RDesWriteStream w(record);
	w.WriteInt32L(1);						// the record's version
	w.WriteInt32L(aStatus);
	w.WriteInt32L(packet.Length());
	w << static_cast<const TDesC8&>(packet);
	w.CommitL();
	w.Close();
	if (iResponseCallback)
		iResponseCallback->ProcessResponseL(aCommand->CommandId(), aCommand->TransId(), record);
	}

TAny* NewHapticsL(TAny* aInitParams)
	{
	return CHapticsBridge::NewL(aInitParams);
	}

const TImplementationProxy KProxy[] = { IMPLEMENTATION_PROXY_ENTRY(0x2001CB6E, NewHapticsL) };

}

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aCount)
	{
	aCount = sizeof(KProxy) / sizeof(KProxy[0]);
	return KProxy;
	}
